#include "auto_aled.h"

#include <algorithm>
#include <cmath>

#include <base/vmath.h>

#include <engine/client.h>
#include <engine/shared/config.h>

#include <generated/protocol.h>

#include <game/client/gameclient.h>
#include <game/client/prediction/entities/character.h>
#include <game/client/prediction/gameworld.h>
#include <game/collision.h>
#include <game/gamecore.h>
#include <game/mapitems.h>

static constexpr int AUTO_ALED_AIM_SCALE = 100000;
// Same hammer hit check as the game: the projectile starts at ProximityRadius *
// 0.75 (21) from the tee and hits tees whose center is closer than
// ProximityRadius * 1.5 - 2 (40).
static constexpr float AUTO_ALED_HAMMER_START = CCharacterCore::PhysicalSize() * 0.75f;
static constexpr float AUTO_ALED_HAMMER_HIT_RADIUS = CCharacterCore::PhysicalSize() * 1.5f - 2.0f;
static constexpr float AUTO_ALED_HOOK_MARGIN = 12.0f;
static constexpr float AUTO_ALED_DRAG_DIST = CCharacterCore::PhysicalSize() * 1.5f;
static constexpr float AUTO_ALED_MOVE_DIST = AUTO_ALED_DRAG_DIST + 12.0f;

void CAutoAled::OnReset()
{
	for(int i = 0; i < NUM_DUMMIES; i++)
	{
		m_aLastTick[i] = -1;
		m_aSavedFire[i] = 0;
		m_aAppliedFire[i] = 0;
		m_aFireOverridden[i] = false;
		m_aSavedHook[i] = 0;
		m_aHookOverridden[i] = false;
		m_aSavedWeapon[i] = 0;
		m_aWeaponOverridden[i] = false;
		m_aSavedDirection[i] = 0;
		m_aDirectionOverridden[i] = false;
	}
}

void CAutoAled::OnSnapInput(CNetObj_PlayerInput &Input, int Slot)
{
	if(Slot < 0 || Slot >= NUM_DUMMIES)
		return;

	auto RestoreOverrides = [&]() {
		if(m_aFireOverridden[Slot])
		{
			Input.m_Fire = m_aSavedFire[Slot];
			m_aFireOverridden[Slot] = false;
		}
		if(m_aHookOverridden[Slot])
		{
			Input.m_Hook = m_aSavedHook[Slot];
			m_aHookOverridden[Slot] = false;
		}
		if(m_aWeaponOverridden[Slot])
		{
			Input.m_WantedWeapon = m_aSavedWeapon[Slot];
			m_aWeaponOverridden[Slot] = false;
		}
		if(m_aDirectionOverridden[Slot])
		{
			Input.m_Direction = m_aSavedDirection[Slot];
			m_aDirectionOverridden[Slot] = false;
		}
	};

	if(g_Config.m_ClAutoAled == 0 || Client()->State() != IClient::STATE_ONLINE)
	{
		RestoreOverrides();
		m_aLastTick[Slot] = -1;
		return;
	}

	const int Tick = Client()->PredGameTick(Slot);
	if(Tick <= 0)
		return;
	// Several frames can send the same tick. Keep the input of the first call.
	if(Tick == m_aLastTick[Slot])
		return;
	m_aLastTick[Slot] = Tick;
	RestoreOverrides();

	const int ActiveId = GameClient()->m_aLocalIds[Slot];
	const int TargetId = GameClient()->m_aLocalIds[!Slot];
	if(ActiveId < 0 || ActiveId >= MAX_CLIENTS || TargetId < 0 || TargetId >= MAX_CLIENTS || ActiveId == TargetId)
		return;
	if(GameClient()->m_Snap.m_pGameInfoObj && (GameClient()->m_Snap.m_pGameInfoObj->m_GameStateFlags & GAMESTATEFLAG_PAUSED))
		return;

	CGameWorld &World = GameClient()->m_PredictedWorld;
	CCharacter *pActiveChar = World.GetCharacterById(ActiveId);
	CCharacter *pTargetChar = World.GetCharacterById(TargetId);
	if(!pActiveChar || !pTargetChar)
		return;
	// The active tee must be able to use the hook and the hammer.
	if(pActiveChar->m_FreezeTime > 0)
		return;

	const CCharacterCore &Active = GameClient()->m_aClients[ActiveId].m_RegularPredicted;
	const CCharacterCore &Target = GameClient()->m_aClients[TargetId].m_RegularPredicted;
	const CTuningParams *pTuning = &Active.m_Tuning;

	const vec2 ActivePos = Active.m_Pos;
	const vec2 TargetPos = Target.m_Pos;
	const float Dist = distance(ActivePos, TargetPos);

	// Aled unfreezes a frozen teammate.
	if(pTargetChar->m_FreezeTime <= 0)
		return;

	vec2 TargetDir = TargetPos - ActivePos;
	if(length(TargetDir) < 0.001f)
		TargetDir = vec2(0.0f, -1.0f);
	TargetDir = normalize(TargetDir);

	const vec2 HammerStart = ActivePos + TargetDir * AUTO_ALED_HAMMER_START;
	const bool InHammerHit = distance(TargetPos, HammerStart) < AUTO_ALED_HAMMER_HIT_RADIUS;

	const CCollision *pCollision = GameClient()->Collision();
	const int TargetIndex = pCollision->GetPureMapIndex(TargetPos);
	const int TargetTile = pCollision->GetTileIndex(TargetIndex);
	const int TargetFrontTile = pCollision->GetFrontTileIndex(TargetIndex);
	const bool OnFreezeTile = TargetTile == TILE_FREEZE || TargetFrontTile == TILE_FREEZE;

	const bool HasHammer = Active.m_aWeapons[WEAPON_HAMMER].m_Got && !Active.m_HammerHitDisabled;
	// A hammer hit inside freeze unfreezes for one tick only, then the target
	// freezes again. Pull the target off the freeze tile before hammering.
	const bool WantHammer = HasHammer && InHammerHit && !OnFreezeTile;

	const float HookLength = pTuning->m_HookLength;
	const bool HookAttached = Active.m_HookState == HOOK_GRABBED && Active.HookedPlayer() == TargetId;
	bool WantHook = false;
	// On the hammer tick release the hook, so the teammate is not dragged after
	// the hit and stays off the freeze tile.
	if(!WantHammer && pTuning->m_PlayerHooking && !Active.m_HookHitDisabled)
	{
		if(HookAttached)
		{
			// Keep the hook held while the frozen teammate is pulled in.
			WantHook = Dist > CCharacterCore::PhysicalSize() && Dist < HookLength + 24.0f;
		}
		else if((OnFreezeTile || !InHammerHit) && Active.m_HookState == HOOK_IDLE && HasHammer && Dist > CCharacterCore::PhysicalSize() && Dist < HookLength - AUTO_ALED_HOOK_MARGIN)
		{
			// The hook ignores hookthrough walls, so the collision line must be clear.
			WantHook = pCollision->IntersectLineTeleHook(ActivePos, TargetPos, nullptr, nullptr, nullptr) == 0;
		}
	}

	// The hook pulls only when the distance is greater than the tee size.
	// Move the main tee away only while the frozen teammate is still on the
	// freeze tile and the distance is too short for the pull. With a larger
	// distance the main tee stays in place and the hook pulls the teammate
	// toward it (for example upward for an upper aled).
	const bool PullAway = OnFreezeTile && HookAttached && Dist < AUTO_ALED_MOVE_DIST;
	if(!WantHammer && !WantHook && !PullAway)
		return;

	// Aim at the teammate or at the point it will be pulled to next tick.
	vec2 AimPos = TargetPos;
	if(HookAttached)
		AimPos = TargetPos + Target.m_Vel;
	vec2 AimDir = AimPos - ActivePos;
	if(length(AimDir) < 0.001f)
		AimDir = TargetDir;
	AimDir = normalize(AimDir);
	Input.m_TargetX = (int)std::lround(AimDir.x * (float)AUTO_ALED_AIM_SCALE);
	Input.m_TargetY = (int)std::lround(AimDir.y * (float)AUTO_ALED_AIM_SCALE);
	if(Input.m_TargetX == 0 && Input.m_TargetY == 0)
		Input.m_TargetY = -1;
	if(PullAway)
	{
		// Move the main tee away from the teammate so the hook starts pulling.
		const float DeltaX = ActivePos.x - TargetPos.x;
		int Direction = DeltaX >= 0.0f ? 1 : -1;
		if(std::fabs(DeltaX) < 0.001f)
			Direction = TargetDir.x >= 0.0f ? -1 : 1;
		if(Input.m_Direction != Direction)
		{
			m_aSavedDirection[Slot] = Input.m_Direction;
			Input.m_Direction = Direction;
			m_aDirectionOverridden[Slot] = true;
		}
	}
	if(WantHook)
	{
		if(Input.m_Hook != 1)
		{
			m_aSavedHook[Slot] = Input.m_Hook;
			Input.m_Hook = 1;
			m_aHookOverridden[Slot] = true;
		}
	}
	if(WantHammer || HookAttached)
	{
		if(Input.m_WantedWeapon != WEAPON_HAMMER + 1)
		{
			m_aSavedWeapon[Slot] = Input.m_WantedWeapon;
			Input.m_WantedWeapon = WEAPON_HAMMER + 1;
			m_aWeaponOverridden[Slot] = true;
		}
	}

	if(WantHammer)
	{
		m_aSavedFire[Slot] = Input.m_Fire;
		Input.m_Fire = (Input.m_Fire + 1) & INPUT_STATE_MASK;
		m_aAppliedFire[Slot] = Input.m_Fire;
		m_aFireOverridden[Slot] = true;
	}
}
