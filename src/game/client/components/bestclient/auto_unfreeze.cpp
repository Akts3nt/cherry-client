#include "auto_unfreeze.h"

#include <algorithm>
#include <cmath>
#include <vector>

#include <base/vmath.h>

#include <engine/client.h>
#include <engine/graphics.h>
#include <engine/shared/config.h>
#include <engine/textrender.h>

#include <generated/protocol.h>

#include <game/client/gameclient.h>
#include <game/client/prediction/entities/character.h>
#include <game/client/prediction/gameworld.h>
#include <game/collision.h>
#include <game/gamecore.h>
#include <game/localization.h>
#include <game/mapitems.h>

static constexpr float AUTO_UNFREEZE_ANGLE_STEP = 0.034907f; // 2 degrees
static constexpr int AUTO_UNFREEZE_REFINE_STEPS = 8;
static constexpr int AUTO_UNFREEZE_MAX_SCAN_TICKS = 200;
static constexpr int AUTO_UNFREEZE_MAX_BOUNCES = 6;
static constexpr int AUTO_UNFREEZE_MAX_LATE_TICKS = 4;
static constexpr int AUTO_UNFREEZE_AIM_SCALE = 100000;
// Take out the laser when the predicted freeze starts within this many ticks.
static constexpr int AUTO_UNFREEZE_DRAW_TICKS = 10;
// Fire this many ticks before the latest safe moment. This covers late input
// and gives the angle search more ticks to find a safe laser path.
static constexpr int AUTO_UNFREEZE_DELAY_TICKS = 4;

namespace
{
	struct SAutoUnfreezeTiles
	{
		bool m_Freeze = false;
		bool m_Unfreeze = false;
		bool m_DeepFreeze = false;
		bool m_DeepUnfreeze = false;
		bool m_LiveFreeze = false;
		bool m_LiveUnfreeze = false;
		bool m_Death = false;
	};

	// Tiles the tee touches while it moves from From to To, the same way
	// CCharacter::HandleTiles checks them.
	void ScanAutoUnfreezeTiles(const CCollision *pCollision, vec2 From, vec2 To, SAutoUnfreezeTiles &Tiles)
	{
		auto Check = [&](int Index) {
			if(Index < 0)
				return;
			const int Tile = pCollision->GetTileIndex(Index);
			const int FrontTile = pCollision->GetFrontTileIndex(Index);
			auto Is = [&](int Wanted) { return Tile == Wanted || FrontTile == Wanted; };
			Tiles.m_Freeze = Tiles.m_Freeze || Is(TILE_FREEZE);
			Tiles.m_Unfreeze = Tiles.m_Unfreeze || Is(TILE_UNFREEZE);
			Tiles.m_DeepFreeze = Tiles.m_DeepFreeze || Is(TILE_DFREEZE);
			Tiles.m_DeepUnfreeze = Tiles.m_DeepUnfreeze || Is(TILE_DUNFREEZE);
			Tiles.m_LiveFreeze = Tiles.m_LiveFreeze || Is(TILE_LFREEZE);
			Tiles.m_LiveUnfreeze = Tiles.m_LiveUnfreeze || Is(TILE_LUNFREEZE);
			Tiles.m_Death = Tiles.m_Death || Is(TILE_DEATH);
		};

		const std::vector<int> vIndices = pCollision->GetMapIndices(From, To);
		if(vIndices.empty())
			Check(pCollision->GetPureMapIndex(To));
		else
			for(const int Index : vIndices)
				Check(Index);
	}

	bool IsOnAutoUnfreezeTile(const CCollision *pCollision, vec2 Pos)
	{
		const int Index = pCollision->GetPureMapIndex(Pos);
		const int Tile = pCollision->GetTileIndex(Index);
		const int FrontTile = pCollision->GetFrontTileIndex(Index);
		return Tile == TILE_FREEZE || FrontTile == TILE_FREEZE ||
		       Tile == TILE_DFREEZE || FrontTile == TILE_DFREEZE ||
		       Tile == TILE_LFREEZE || FrontTile == TILE_LFREEZE;
	}
} // namespace

void CAutoUnfreeze::OnReset()
{
	for(int i = 0; i < NUM_DUMMIES; i++)
	{
		m_aLastShotTick[i] = 0;
		m_aLastProcessedTick[i] = -1;
		m_aSavedFire[i] = 0;
		m_aAppliedFire[i] = 0;
		m_aFireOverridden[i] = false;
		m_aPrevPos[i] = vec2(0.0f, 0.0f);
		m_abPrevPosValid[i] = false;
	}
}

int CAutoUnfreeze::EstimateShotDelayTicks(int Slot) const
{
	// Ping is a round trip: the snapshot we have is already old, and our input
	// needs one more trip to reach the server. The predicted tick already
	// leads the snapshot, so only the part the lead does not cover delays the
	// shot. The server then moves the input to its current tick + 1.
	const int PingMs = std::clamp(GameClient()->m_Snap.m_pLocalInfo ? GameClient()->m_Snap.m_pLocalInfo->m_Latency : 0, 0, 500);
	constexpr int MsPerTick = 1000 / SERVER_TICK_SPEED;
	const int OneWayTicks = (PingMs + 2 * MsPerTick - 1) / (2 * MsPerTick);
	const int Lead = Client()->PredGameTick(Slot) - Client()->GameTick(Slot);
	return std::clamp(2 * OneWayTicks + 1 - Lead, 0, AUTO_UNFREEZE_MAX_LATE_TICKS);
}

bool CAutoUnfreeze::SimulateLaser(const SAutoUnfreezeSample *pSamples, int NumSamples, int LaunchIndex, float Angle, const CTuningParams *pTuning, const CCollision *pCollision, int &OutHitIndex, float &OutClearance) const
{
	if(LaunchIndex < 0 || LaunchIndex >= NumSamples)
		return false;

	// CCharacter uses its full proximity radius (PhysicalSize) as the laser hit radius.
	const float TargetRadius = CCharacterCore::PhysicalSize();
	vec2 Dir(std::cos(Angle), std::sin(Angle));
	// The laser starts where the tee is on the tick the input is applied.
	vec2 Pos = pSamples[LaunchIndex].m_Pos;
	float Energy = pTuning->m_LaserReach;
	const int BounceTicks = std::max(1, (int)(SERVER_TICK_SPEED * pTuning->m_LaserBounceDelay / 1000.0f) + 1);
	const int MaxBounces = std::min((int)pTuning->m_LaserBounceNum, AUTO_UNFREEZE_MAX_BOUNCES);

	for(int Bounce = 0; Bounce <= MaxBounces && Energy > 0.0f; Bounce++)
	{
		const vec2 To = Pos + Dir * Energy;
		vec2 EndPos = To;
		int TeleNumber = 0;
		const int Res = pCollision->IntersectLineTeleWeapon(Pos, To, nullptr, &EndPos, &TeleNumber);

		// The laser cannot hit the shooter on the first tick. It can hit the
		// shooter only on a tick when it bounces, and it checks the whole
		// segment from the previous bounce point at the tee position of that tick.
		if(Bounce >= 1)
		{
			const int HitIndex = LaunchIndex + Bounce * BounceTicks;
			if(HitIndex >= NumSamples)
				return false;
			const SAutoUnfreezeSample &HitSample = pSamples[HitIndex];
			vec2 At;
			if(closest_point_on_line(Pos, EndPos, HitSample.m_Pos, At))
			{
				const float Dist = distance(HitSample.m_Pos, At);
				if(Dist < TargetRadius)
				{
					// The laser stops at the tee it touches. A hit before the freeze
					// or while the tee stays frozen wastes the shot, so the path is bad.
					if(!HitSample.CanUnfreeze())
						return false;
					OutHitIndex = HitIndex;
					OutClearance = TargetRadius - Dist;
					return true;
				}
			}
		}

		if(!Res)
			return false;

		// The teleport exit is random, so the returning path cannot be predicted.
		if(Res == TILE_TELEINWEAPON && TeleNumber > 0)
			return false;

		// Reflect the laser from the wall, the same way CLaser::DoBounce does.
		const vec2 From = Pos;
		Pos = EndPos;
		vec2 TempPos = Pos;
		vec2 TempDir = Dir * 4.0f;
		pCollision->MovePoint(&TempPos, &TempDir, 1.0f, nullptr);
		Pos = TempPos;
		if(length(TempDir) < 0.001f)
			return false;
		Dir = normalize(TempDir);

		const float Distance = distance(From, Pos);
		Energy -= Distance + pTuning->m_LaserBounceCost;
		if(Bounce + 1 > (int)pTuning->m_LaserBounceNum)
			return false;
	}

	return false;
}

void CAutoUnfreeze::OnSnapInput(CNetObj_PlayerInput &Input, int Slot)
{
	if(Slot < 0 || Slot >= NUM_DUMMIES)
		return;

	// Release our temporary fire override once the sent input comes back.
	if(m_aFireOverridden[Slot])
	{
		if(Input.m_Fire == m_aAppliedFire[Slot])
			Input.m_Fire = m_aSavedFire[Slot];
		m_aFireOverridden[Slot] = false;
	}

	if(g_Config.m_ClAutoUnfreeze == 0)
	{
		m_abPrevPosValid[Slot] = false;
		return;
	}
	if(Client()->State() != IClient::STATE_ONLINE)
	{
		m_abPrevPosValid[Slot] = false;
		return;
	}

	const int Me = GameClient()->m_aLocalIds[Slot];
	if(Me < 0 || Me >= MAX_CLIENTS)
		return;
	if(GameClient()->m_Snap.m_pGameInfoObj && (GameClient()->m_Snap.m_pGameInfoObj->m_GameStateFlags & GAMESTATEFLAG_PAUSED))
		return;

	// The input carries the predicted tick. The server applies it on that tick
	// when it arrives in time, so this tick is the predicted shot tick.
	const int Tick = Client()->PredGameTick(Slot);
	if(Tick <= 0)
		return;
	if(Tick < m_aLastProcessedTick[Slot])
		m_aLastProcessedTick[Slot] = -1;
	if(Tick == m_aLastProcessedTick[Slot])
		return;
	m_aLastProcessedTick[Slot] = Tick;

	CGameWorld &World = GameClient()->m_PredictedWorld;
	CCharacter *pTee = World.GetCharacterById(Me);
	if(!pTee)
		return;
	const CCharacterCore *pCore = pTee->Core();

	// A frozen tee cannot fire, so the shot must be made before the freeze starts.
	if(pTee->m_FreezeTime > 0 || pCore->m_Super || pCore->m_Invincible || pCore->m_DeepFrozen)
	{
		return;
	}
	if(GameClient()->m_aClients[Me].m_FreezeEnd != 0)
		return;

	// A returning laser can unfreeze only a DDRace tee that lasers can hit.
	if(World.m_WorldConfig.m_OldLaser || !World.m_WorldConfig.m_IsDDRace || pCore->m_LaserHitDisabled)
		return;
	if(!pCore->m_aWeapons[WEAPON_LASER].m_Got || pCore->m_aWeapons[WEAPON_LASER].m_Ammo == 0)
		return;

	const vec2 CurrentRegularPos = GameClient()->m_aClients[Me].m_RegularPredicted.m_Pos;
	const vec2 PrevRegularPos = m_abPrevPosValid[Slot] && distance(m_aPrevPos[Slot], CurrentRegularPos) < 128.0f ? m_aPrevPos[Slot] : CurrentRegularPos;
	m_aPrevPos[Slot] = CurrentRegularPos;
	m_abPrevPosValid[Slot] = true;

	const CTuningParams *pTuning = &GameClient()->m_aTuning[Slot];
	const int BounceTicks = std::max(1, (int)(SERVER_TICK_SPEED * pTuning->m_LaserBounceDelay / 1000.0f) + 1);
	const int MaxBounces = std::min((int)pTuning->m_LaserBounceNum, AUTO_UNFREEZE_MAX_BOUNCES);
	if(MaxBounces <= 0)
		return;

	const int MaxLate = EstimateShotDelayTicks(Slot);
	const int ScanTicks = std::clamp(std::max(MaxLate + BounceTicks * MaxBounces + 2, AUTO_UNFREEZE_DRAW_TICKS + 1), 16, AUTO_UNFREEZE_MAX_SCAN_TICKS);

	// Predict the tee's movement, velocity and freeze state tick by tick.
	// aSamples[k] is the tee state at the start of tick Tick + k: the state the
	// server uses when it fires the laser (k = 0) and when the returning laser
	// checks hits (k = LaunchIndex + Bounce * BounceTicks).
	SAutoUnfreezeSample aSamples[AUTO_UNFREEZE_MAX_SCAN_TICKS + 1];
	const CCollision *pCollision = GameClient()->Collision();
	CCharacterCore Sim = GameClient()->m_aClients[Me].m_RegularPredicted;
	// Keep the simulated tick away from the real predicted world.
	CWorldCore EmptyWorld;
	Sim.SetCoreWorld(&EmptyWorld, GameClient()->Collision(), nullptr);

	int FreezeTime = 0;
	int FreezeStart = Sim.m_FreezeStart;

	aSamples[0].m_Pos = Sim.m_Pos;
	aSamples[0].m_Vel = Sim.m_Vel;
	aSamples[0].m_Frozen = false;
	aSamples[0].m_OnFreezeTile = IsOnAutoUnfreezeTile(pCollision, Sim.m_Pos);
	aSamples[0].m_DeepFrozen = Sim.m_DeepFrozen;
	aSamples[0].m_LiveFrozen = Sim.m_LiveFrozen;
	int NumSamples = 1;

	vec2 HandlePrevPos = PrevRegularPos;
	auto DoFreeze = [&](int StepTick) {
		if(Sim.m_Super || Sim.m_Invincible)
			return;
		if(FreezeTime > 3 * SERVER_TICK_SPEED)
			return;
		if(FreezeStart < StepTick - SERVER_TICK_SPEED)
		{
			FreezeTime = 3 * SERVER_TICK_SPEED;
			FreezeStart = StepTick;
		}
	};

	for(int s = 0; s < ScanTicks; s++)
	{
		const int StepTick = Tick + s;
		const vec2 StepStartPos = Sim.m_Pos;
		CNetObj_PlayerInput SimInput = Input;
		if(Sim.m_LiveFrozen)
		{
			SimInput.m_Direction = 0;
			SimInput.m_Jump = 0;
		}
		if(FreezeTime > 0)
		{
			FreezeTime--;
			SimInput.m_Direction = 0;
			SimInput.m_Jump = 0;
			SimInput.m_Hook = 0;
			if(FreezeTime == 1)
			{
				// CCharacter::Unfreeze
				FreezeTime = 0;
				FreezeStart = 0;
			}
		}

		// The tee keeps its momentum: Tick changes the velocity, Move applies it.
		Sim.m_Input = SimInput;
		Sim.Tick(true, false);

		// DDRacePostCoreTick: deep freeze keeps the tee frozen while it lasts.
		if(Sim.m_DeepFrozen && !Sim.m_Super && !Sim.m_Invincible)
			DoFreeze(StepTick);

		// DDRacePostCoreTick handles the tiles the tee moved over on the
		// previous tick. That includes the current position.
		SAutoUnfreezeTiles Tiles;
		ScanAutoUnfreezeTiles(pCollision, HandlePrevPos, StepStartPos, Tiles);
		if(Tiles.m_Death)
			break;

		const bool NoFreeze = Sim.m_Super || Sim.m_Invincible;
		if(Tiles.m_Freeze && !NoFreeze && !Sim.m_DeepFrozen)
			DoFreeze(StepTick);
		else if(Tiles.m_Unfreeze && !Sim.m_DeepFrozen)
		{
			if(FreezeTime > 0)
			{
				FreezeTime = 0;
				FreezeStart = 0;
			}
		}

		if(Tiles.m_DeepFreeze && !NoFreeze && !Sim.m_DeepFrozen)
			Sim.m_DeepFrozen = true;
		else if(Tiles.m_DeepUnfreeze && !NoFreeze && Sim.m_DeepFrozen)
			Sim.m_DeepFrozen = false;

		if(Tiles.m_LiveFreeze && !NoFreeze)
			Sim.m_LiveFrozen = true;
		else if(Tiles.m_LiveUnfreeze && !NoFreeze)
			Sim.m_LiveFrozen = false;

		Sim.Move();
		Sim.Quantize();

		SAutoUnfreezeSample &Sample = aSamples[s + 1];
		Sample.m_Pos = Sim.m_Pos;
		Sample.m_Vel = Sim.m_Vel;
		Sample.m_Frozen = FreezeTime > 0;
		Sample.m_OnFreezeTile = IsOnAutoUnfreezeTile(pCollision, Sim.m_Pos);
		Sample.m_DeepFrozen = Sim.m_DeepFrozen;
		Sample.m_LiveFrozen = Sim.m_LiveFrozen;
		NumSamples = s + 2;
		HandlePrevPos = StepStartPos;
	}

	// First tick where the tee is already frozen at the start of the tick.
	int FreezeTick = -1;
	for(int i = 1; i < NumSamples; i++)
	{
		if(aSamples[i].m_Frozen)
		{
			FreezeTick = i;
			break;
		}
	}
	if(FreezeTick <= 0)
		return;

	// The tee is likely to touch a freeze tile: take out the laser early.
	const bool LaserActive = pCore->m_ActiveWeapon == WEAPON_LASER;
	if(FreezeTick <= AUTO_UNFREEZE_DRAW_TICKS && !LaserActive)
		Input.m_WantedWeapon = WEAPON_LASER + 1;

	// The tee can shoot only when the laser is in its hands.
	if(!LaserActive)
		return;

	if(pCore->m_aWeapons[WEAPON_LASER].m_Ammo == 0)
		return;
	const int CooldownTicks = std::max(1, (int)(pTuning->GetWeaponFireDelay(WEAPON_LASER) * SERVER_TICK_SPEED) + 1);
	if(m_aLastShotTick[Slot] != 0 && Tick - m_aLastShotTick[Slot] < CooldownTicks)
		return;

	// Fire only when the freeze starts soon. The input can be applied up to
	// MaxLate ticks late, so the window includes MaxLate extra ticks; the shot
	// must still be fired before the freeze starts in the worst case.
	const int DelayTicks = AUTO_UNFREEZE_DELAY_TICKS;
	if(FreezeTick <= MaxLate || FreezeTick > DelayTicks + MaxLate)
		return;

	int BestHitIndex = 0;
	float BestClearance = 0.0f;
	float BestAngle = 0.0f;

	auto TryAngle = [&](float Angle) {
		float MinClearance = 0.0f;
		int FirstHitIndex = 0;
		// The server can apply the input on time or a few ticks late, and the
		// laser then starts from a different tee position. The angle must hit
		// a frozen tee in every case.
		for(int Delay = 0; Delay <= MaxLate; Delay++)
		{
			int HitIndex = 0;
			float Clearance = 0.0f;
			if(!SimulateLaser(aSamples, NumSamples, Delay, Angle, pTuning, pCollision, HitIndex, Clearance))
				return;
			if(Delay == 0 || Clearance < MinClearance)
				MinClearance = Clearance;
			if(FirstHitIndex == 0 || HitIndex < FirstHitIndex)
				FirstHitIndex = HitIndex;
		}
		if(BestHitIndex == 0 || MinClearance > BestClearance || (MinClearance == BestClearance && FirstHitIndex < BestHitIndex))
		{
			BestHitIndex = FirstHitIndex;
			BestClearance = MinClearance;
			BestAngle = Angle;
		}
	};

	for(int i = 0; i < 180; i++)
		TryAngle((float)i * AUTO_UNFREEZE_ANGLE_STEP);

	if(BestHitIndex == 0)
		return;

	// Two refinement passes: 0.25 degrees around the coarse result, then 0.03125 degrees.
	float Step = AUTO_UNFREEZE_ANGLE_STEP * 0.125f;
	for(int Stage = 0; Stage < 2; Stage++)
	{
		const float Center = BestAngle;
		for(int i = -AUTO_UNFREEZE_REFINE_STEPS; i <= AUTO_UNFREEZE_REFINE_STEPS; i++)
		{
			if(i == 0)
				continue;
			TryAngle(Center + (float)i * Step);
		}
		Step *= 0.125f;
	}

	if(BestHitIndex == 0)
		return;

	const vec2 Aim(std::cos(BestAngle), std::sin(BestAngle));
	int AimX = (int)std::lround(Aim.x * (float)AUTO_UNFREEZE_AIM_SCALE);
	int AimY = (int)std::lround(Aim.y * (float)AUTO_UNFREEZE_AIM_SCALE);
	if(AimX == 0 && AimY == 0)
		AimX = 1;
	Input.m_TargetX = AimX;
	Input.m_TargetY = AimY;
	if(Input.m_WantedWeapon != WEAPON_LASER + 1)
		Input.m_WantedWeapon = WEAPON_LASER + 1;

	if((Input.m_Fire & 1) == 0)
	{
		m_aSavedFire[Slot] = Input.m_Fire;
		Input.m_Fire = (Input.m_Fire + 1) & INPUT_STATE_MASK;
		m_aAppliedFire[Slot] = Input.m_Fire;
		m_aFireOverridden[Slot] = true;
	}
	m_aLastShotTick[Slot] = Tick;
}
