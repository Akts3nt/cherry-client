#include "auto_fly.h"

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

static constexpr int AUTO_FLY_AIM_SCALE = 100000;
// The hammer hit check uses the same values as the game: the projectile starts
// at ProximityRadius * 0.75 (21) from the tee and finds tees whose center is
// closer than ProximityRadius * 0.5 + ProximityRadius (14 + 28 = 42).
static constexpr float AUTO_FLY_HAMMER_START = CCharacterCore::PhysicalSize() * 0.75f;
static constexpr float AUTO_FLY_HAMMER_HIT_RADIUS = CCharacterCore::PhysicalSize() * 1.5f - 2.0f;
static constexpr float AUTO_FLY_HOOK_MIN_DIST = 36.0f;

void CAutoFly::OnReset()
{
	for(int i = 0; i < NUM_DUMMIES; i++)
	{
		m_aFire[i] = 0;
		m_abFireInit[i] = false;
		m_aLastTick[i] = -1;
		m_abHookFlyHit[i] = false;
		m_abHookFlyInZone[i] = false;
		m_aLastPseudoHitTick[i] = -1000;
		m_aActiveLastTick[i] = -1;
		m_aSavedActiveHook[i] = 0;
		m_abActiveHookOverridden[i] = false;
	}
}

void CAutoFly::OnActiveInput(CNetObj_PlayerInput &Input, int Slot)
{
	if(Slot < 0 || Slot >= NUM_DUMMIES)
		return;

	auto RestoreHook = [&]() {
		if(m_abActiveHookOverridden[Slot])
		{
			Input.m_Hook = m_aSavedActiveHook[Slot];
			m_abActiveHookOverridden[Slot] = false;
		}
	};

	if(g_Config.m_ClAutoPseudoFly == 0 || Client()->State() != IClient::STATE_ONLINE)
	{
		RestoreHook();
		m_aActiveLastTick[Slot] = -1;
		return;
	}

	const int Tick = Client()->PredGameTick(Slot);
	if(Tick <= 0)
		return;
	// Several frames can send the same tick. Keep the input of the first call.
	if(Tick == m_aActiveLastTick[Slot])
		return;
	m_aActiveLastTick[Slot] = Tick;
	RestoreHook();

	const int ActiveId = GameClient()->m_aLocalIds[Slot];
	const int DummyId = GameClient()->m_aLocalIds[!Slot];
	if(ActiveId < 0 || ActiveId >= MAX_CLIENTS || DummyId < 0 || DummyId >= MAX_CLIENTS || ActiveId == DummyId)
		return;
	if(GameClient()->m_Snap.m_pGameInfoObj && (GameClient()->m_Snap.m_pGameInfoObj->m_GameStateFlags & GAMESTATEFLAG_PAUSED))
		return;

	CGameWorld &World = GameClient()->m_PredictedWorld;
	CCharacter *pActiveChar = World.GetCharacterById(ActiveId);
	CCharacter *pDummyChar = World.GetCharacterById(DummyId);
	if(!pActiveChar || !pDummyChar)
		return;
	// A frozen tee cannot use the hook and the dummy cannot hammer.
	if(pActiveChar->m_FreezeTime > 0 || pDummyChar->m_FreezeTime > 0)
		return;

	const CCharacterCore &Active = GameClient()->m_aClients[ActiveId].m_RegularPredicted;
	const CCharacterCore &Dummy = GameClient()->m_aClients[DummyId].m_RegularPredicted;
	const CTuningParams *pTuning = &Active.m_Tuning;

	const vec2 ActivePos = Active.m_Pos;
	const vec2 DummyPos = Dummy.m_Pos;
	const vec2 DummyVel = Dummy.m_Vel;
	const float Dist = distance(ActivePos, DummyPos);
	const float HookLength = pTuning->m_HookLength;

	// The main tee must stay above the dummy so the dummy can hammer it up.
	if(ActivePos.y >= DummyPos.y - 1.0f)
		return;
	if(!pTuning->m_PlayerHooking || Active.m_HookHitDisabled)
		return;

	// Aim ahead so the hook meets the moving dummy.
	float LeadTicks = 0.0f;
	if(pTuning->m_HookFireSpeed > 1.0f)
		LeadTicks = std::clamp((Dist - CCharacterCore::PhysicalSize() * 1.5f) / pTuning->m_HookFireSpeed, 0.0f, 10.0f);
	const vec2 AimPos = DummyPos + DummyVel * LeadTicks;
	vec2 AimDir = AimPos - ActivePos;
	if(length(AimDir) < 0.001f)
		AimDir = vec2(0.0f, 1.0f);
	AimDir = normalize(AimDir);

	const bool HookAttached = Active.m_HookState == HOOK_GRABBED && Active.HookedPlayer() == DummyId;
	const bool HookFlying = Active.m_HookState == HOOK_FLYING;
	bool WantHook = false;
	if(HookAttached)
	{
		// Keep the hook attached: it holds the dummy near the main tee and
		// pulls it up when the distance grows.
		WantHook = Dist > CCharacterCore::PhysicalSize() && Dist < HookLength + 24.0f;
	}
	else if(HookFlying && Active.HookedPlayer() == -1)
	{
		WantHook = Dist < HookLength + 8.0f;
	}
	else if(Active.m_HookState == HOOK_IDLE && Dist > AUTO_FLY_HOOK_MIN_DIST && Dist < HookLength - 12.0f)
	{
		// The hook ignores hookthrough walls, so the collision line must be clear.
		WantHook = GameClient()->Collision()->IntersectLineTeleHook(ActivePos, AimPos, nullptr, nullptr, nullptr) == 0;
	}

	if(!WantHook && !HookAttached && !HookFlying)
		return;

	// Aim for the hook at the predicted dummy position. While attached, keep
	// aiming at the dummy; the hammer is handled by the dummy input.
	Input.m_TargetX = (int)std::lround(AimDir.x * (float)AUTO_FLY_AIM_SCALE);
	Input.m_TargetY = (int)std::lround(AimDir.y * (float)AUTO_FLY_AIM_SCALE);
	if(Input.m_TargetX == 0 && Input.m_TargetY == 0)
		Input.m_TargetY = 1;
	if(WantHook && Input.m_Hook != 1)
	{
		m_aSavedActiveHook[Slot] = Input.m_Hook;
		Input.m_Hook = 1;
		m_abActiveHookOverridden[Slot] = true;
	}
}

bool CAutoFly::OnDummyInput(CNetObj_PlayerInput &Input, int Slot)
{
	if(Slot < 0 || Slot >= NUM_DUMMIES)
		return false;
	const bool HookFly = g_Config.m_ClAutoHookFly != 0;
	const bool PseudoFly = g_Config.m_ClAutoPseudoFly != 0;
	if(!HookFly && !PseudoFly)
		return false;
	if(Client()->State() != IClient::STATE_ONLINE)
		return false;
	if(!GameClient()->PredictDummy())
		return false;

	const int ActiveSlot = !Slot;
	const int DummyId = GameClient()->m_aLocalIds[Slot];
	const int ActiveId = GameClient()->m_aLocalIds[ActiveSlot];
	if(DummyId < 0 || DummyId >= MAX_CLIENTS || ActiveId < 0 || ActiveId >= MAX_CLIENTS)
		return false;
	if(DummyId == ActiveId)
		return false;
	if(GameClient()->m_Snap.m_pGameInfoObj && (GameClient()->m_Snap.m_pGameInfoObj->m_GameStateFlags & GAMESTATEFLAG_PAUSED))
		return false;

	CCharacter *pDummyChar = GameClient()->m_PredictedWorld.GetCharacterById(DummyId);
	CCharacter *pActiveChar = GameClient()->m_PredictedWorld.GetCharacterById(ActiveId);
	if(!pDummyChar || !pActiveChar)
		return false;
	// A frozen tee cannot use the hook or weapons.
	if(pDummyChar->m_FreezeTime > 0)
		return false;

	const CCharacterCore &Dummy = GameClient()->m_aClients[DummyId].m_RegularPredicted;
	const CCharacterCore &Active = GameClient()->m_aClients[ActiveId].m_RegularPredicted;
	const CTuningParams *pTuning = &Dummy.m_Tuning;

	const int Tick = Client()->PredGameTick(ActiveSlot);
	const bool NewTick = Tick != m_aLastTick[Slot];
	if(NewTick)
		m_aLastTick[Slot] = Tick;

	if(!m_abFireInit[Slot])
	{
		m_aFire[Slot] = Input.m_Fire & INPUT_STATE_MASK;
		m_abFireInit[Slot] = true;
	}

	const vec2 DummyPos = Dummy.m_Pos;
	const vec2 ActivePos = Active.m_Pos;
	const vec2 DummyVel = Dummy.m_Vel;
	const vec2 ActiveVel = Active.m_Vel;
	const float Dist = distance(ActivePos, DummyPos);

	// The hook has a travel time. Aim ahead so it meets the moving tee.
	float LeadTicks = 0.0f;
	if(pTuning->m_HookFireSpeed > 1.0f)
		LeadTicks = std::clamp((Dist - CCharacterCore::PhysicalSize() * 1.5f) / pTuning->m_HookFireSpeed, 0.0f, 10.0f);
	const vec2 AimPos = ActivePos + ActiveVel * LeadTicks;
	vec2 AimDir = AimPos - DummyPos;
	if(length(AimDir) < 0.001f)
		AimDir = vec2(0.0f, -1.0f);
	AimDir = normalize(AimDir);

	const bool DummyHigher = DummyPos.y < ActivePos.y - 1.0f;
	const bool ActiveAbove = ActivePos.y < DummyPos.y - 1.0f;
	const int HookState = Dummy.m_HookState;
	const float HookLength = pTuning->m_HookLength;
	const bool HookAttached = HookState == HOOK_GRABBED && Dummy.HookedPlayer() == ActiveId;

	// Hookfly: the dummy acts only while it is above the active tee. It hooks
	// the lower tee and keeps the hook attached while the active tee is in
	// range. Then it hammers the active tee up.
	bool WantHook = false;
	if(HookFly && DummyHigher && pTuning->m_PlayerHooking && !Dummy.m_HookHitDisabled)
	{
		if(HookState == HOOK_GRABBED)
		{
			if(Dummy.HookedPlayer() == ActiveId)
				WantHook = Dist > CCharacterCore::PhysicalSize() && Dist < HookLength + 24.0f;
		}
		else if(HookState == HOOK_FLYING)
		{
			WantHook = Dist < HookLength + 8.0f;
		}
		else if(HookState == HOOK_IDLE && Dist > AUTO_FLY_HOOK_MIN_DIST && Dist < HookLength - 12.0f)
		{
			// The hook ignores hookthrough walls, so the collision line must be clear.
			WantHook = GameClient()->Collision()->IntersectLineTeleHook(DummyPos, AimPos, nullptr, nullptr, nullptr) == 0;
		}
	}

	// The hammer hits only when the active tee is inside the hammer hit area.
	// Aim at the current position, the hammer hit is instant.
	vec2 TargetDir = ActivePos - DummyPos;
	if(length(TargetDir) < 0.001f)
		TargetDir = vec2(0.0f, -1.0f);
	TargetDir = normalize(TargetDir);
	const vec2 HammerStart = DummyPos + TargetDir * AUTO_FLY_HAMMER_START;
	const bool InHammerHit = distance(ActivePos, HammerStart) < AUTO_FLY_HAMMER_HIT_RADIUS;

	const bool HasHammer = Dummy.m_aWeapons[WEAPON_HAMMER].m_Got && !Dummy.m_HammerHitDisabled;

	// Hook Fly hammers only while the dummy is actually hooking and lifting the
	// active tee. Do one hit per approach, when the active tee is moving closer.
	const bool HookFlyCanHit = HasHammer && HookFly && DummyHigher && HookAttached;
	const bool HookFlyInZone = HookFlyCanHit && InHammerHit;
	const bool HookFlyEntered = HookFlyInZone && !m_abHookFlyInZone[Slot];
	const vec2 RelVel = ActiveVel - DummyVel;
	const bool Approaching = dot(RelVel, normalize(DummyPos - ActivePos)) > 0.0f;
	const bool WantHookFlyHammer = HookFlyInZone && !m_abHookFlyHit[Slot] && (HookFlyEntered || Approaching);
	if(HookFlyInZone && WantHookFlyHammer)
		m_abHookFlyHit[Slot] = true;
	m_abHookFlyInZone[Slot] = HookFlyInZone;
	if(!HookFlyInZone)
		m_abHookFlyHit[Slot] = false;

	// Pseudo Fly hammers while the active tee is above the dummy. The hit
	// interval limits how often the dummy presses fire.
	const int HitDelayMs = g_Config.m_ClAutoPseudoFlyHitDelay;
	const int HitDelayTicks = HitDelayMs > 0 ? std::max(1, HitDelayMs * SERVER_TICK_SPEED / 1000) : 0;
	const bool PseudoReady = HitDelayTicks <= 0 || Tick - m_aLastPseudoHitTick[Slot] >= HitDelayTicks;
	const bool WantPseudoHammer = HasHammer && PseudoFly && ActiveAbove && InHammerHit && PseudoReady;
	const bool WantHammer = WantHookFlyHammer || WantPseudoHammer;
	const bool NeedHammer = HasHammer && ((HookFly && DummyHigher && HookAttached) || (PseudoFly && ActiveAbove));

	if(NewTick)
	{
		int &Fire = m_aFire[Slot];
		if(WantHammer)
		{
			Fire = (Fire + 1) & INPUT_STATE_MASK;
			if(WantPseudoHammer)
				m_aLastPseudoHitTick[Slot] = Tick;
		}
		else if(Fire & INPUT_STATE_MASK)
			Fire = (Fire + 1) & INPUT_STATE_MASK;
	}

	const vec2 OutDir = WantHammer ? TargetDir : AimDir;
	Input.m_TargetX = (int)std::lround(OutDir.x * (float)AUTO_FLY_AIM_SCALE);
	Input.m_TargetY = (int)std::lround(OutDir.y * (float)AUTO_FLY_AIM_SCALE);
	if(Input.m_TargetX == 0 && Input.m_TargetY == 0)
		Input.m_TargetY = -1;
	Input.m_Hook = WantHook ? 1 : 0;
	Input.m_Fire = m_aFire[Slot];
	// Keep the hammer ready before the active tee gets into reach, so the
	// weapon switch does not delay the next hit.
	if(NeedHammer)
		Input.m_WantedWeapon = WEAPON_HAMMER + 1;
	return true;
}
