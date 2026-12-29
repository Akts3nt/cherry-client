#ifndef GAME_CLIENT_COMPONENTS_BESTCLIENT_AUTO_FLY_H
#define GAME_CLIENT_COMPONENTS_BESTCLIENT_AUTO_FLY_H

#include <engine/client/enums.h>

#include <generated/protocol.h>

#include <game/client/component.h>

// Automates the local tees for hookfly and pseudofly.
// Hook Fly: the dummy hooks and hammers the active tee with one hit per approach.
// Pseudo Fly: the active tee hooks the dummy automatically, the dummy hammers
// the active tee while it is above the dummy.
class CAutoFly : public CComponent
{
public:
	int Sizeof() const override { return sizeof(*this); }

	void OnReset() override;
	// Called with the input of the inactive local tee. Returns true when the
	// automation wrote the input and it must be sent.
	bool OnDummyInput(CNetObj_PlayerInput &Input, int Slot);
	// Called with the input of the active local tee before it is sent.
	void OnActiveInput(CNetObj_PlayerInput &Input, int Slot);

private:
	int m_aFire[NUM_DUMMIES] = {};
	bool m_abFireInit[NUM_DUMMIES] = {};
	int m_aLastTick[NUM_DUMMIES] = {-1, -1};
	bool m_abHookFlyHit[NUM_DUMMIES] = {};
	bool m_abHookFlyInZone[NUM_DUMMIES] = {};
	int m_aLastPseudoHitTick[NUM_DUMMIES] = {-1000, -1000};
	int m_aActiveLastTick[NUM_DUMMIES] = {-1, -1};
	int m_aSavedActiveHook[NUM_DUMMIES] = {};
	bool m_abActiveHookOverridden[NUM_DUMMIES] = {};
};

#endif
