#ifndef GAME_CLIENT_COMPONENTS_BESTCLIENT_AUTO_ALED_H
#define GAME_CLIENT_COMPONENTS_BESTCLIENT_AUTO_ALED_H

#include <engine/client/enums.h>

#include <generated/protocol.h>

#include <game/client/component.h>

// Automates the active tee for aled: hooks a frozen local teammate and hammers
// it so the teammate gets unfrozen near the freeze edge.
class CAutoAled : public CComponent
{
public:
	int Sizeof() const override { return sizeof(*this); }

	void OnReset() override;
	// Called with the input of the active local tee before it is sent.
	void OnSnapInput(CNetObj_PlayerInput &Input, int Slot);

private:
	int m_aLastTick[NUM_DUMMIES] = {-1, -1};
	int m_aSavedFire[NUM_DUMMIES] = {};
	int m_aAppliedFire[NUM_DUMMIES] = {};
	bool m_aFireOverridden[NUM_DUMMIES] = {};
	int m_aSavedHook[NUM_DUMMIES] = {};
	bool m_aHookOverridden[NUM_DUMMIES] = {};
	int m_aSavedWeapon[NUM_DUMMIES] = {};
	bool m_aWeaponOverridden[NUM_DUMMIES] = {};
	int m_aSavedDirection[NUM_DUMMIES] = {};
	bool m_aDirectionOverridden[NUM_DUMMIES] = {};
};

#endif
