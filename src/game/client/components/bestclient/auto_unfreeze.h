#ifndef GAME_CLIENT_COMPONENTS_BESTCLIENT_AUTO_UNFREEZE_H
#define GAME_CLIENT_COMPONENTS_BESTCLIENT_AUTO_UNFREEZE_H

#include <base/vmath.h>

#include <engine/client/enums.h>

#include <generated/protocol.h>

#include <game/client/component.h>

// Predicted state of the tee at the start of one tick (before the tee ticks).
struct SAutoUnfreezeSample
{
	vec2 m_Pos;
	vec2 m_Vel;
	bool m_Frozen;
	bool m_OnFreezeTile;
	bool m_DeepFrozen;
	bool m_LiveFrozen;

	// A laser hit clears the freeze for good only when the tee is frozen
	// and not standing on a freeze tile.
	bool CanUnfreeze() const { return m_Frozen && !m_OnFreezeTile && !m_DeepFrozen; }
};

class CAutoUnfreeze : public CComponent
{
public:
	int Sizeof() const override { return sizeof(*this); }

	void OnReset() override;
	void OnSnapInput(CNetObj_PlayerInput &Input, int Slot);

private:
	bool SimulateLaser(const SAutoUnfreezeSample *pSamples, int NumSamples, int LaunchIndex, float Angle, const struct CTuningParams *pTuning, const class CCollision *pCollision, int &OutHitIndex, float &OutClearance) const;
	int EstimateShotDelayTicks(int Slot) const;

	int m_aLastShotTick[NUM_DUMMIES] = {};
	int m_aLastProcessedTick[NUM_DUMMIES] = {-1, -1};
	int m_aSavedFire[NUM_DUMMIES] = {};
	int m_aAppliedFire[NUM_DUMMIES] = {};
	bool m_aFireOverridden[NUM_DUMMIES] = {};
	// Position of the regular predicted tee at the previous tick. The freeze
	// check of the next tick also covers the movement since this position.
	vec2 m_aPrevPos[NUM_DUMMIES] = {};
	bool m_abPrevPosValid[NUM_DUMMIES] = {};
};

#endif
