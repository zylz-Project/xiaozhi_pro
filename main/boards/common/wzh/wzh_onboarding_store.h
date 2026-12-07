#ifndef WZH_ONBOARDING_STORE_H_
#define WZH_ONBOARDING_STORE_H_

#include "wzh_onboarding_progress.h"

namespace wzh {

// A single versioned NVS record keeps progress coherent across power loss.
// Readers accept versions 1 through 3, including existing mini-program records.
// Old installations with wzh_web/setup_guide=1 migrate as already complete.
bool LoadOnboardingProgress(OnboardingProgress& progress);
// Read-only variant for status polling, including the legacy completion flag.
bool PeekOnboardingProgress(OnboardingProgress& progress);
bool SaveOnboardingProgress(const OnboardingProgress& progress);
uint32_t GetOnboardingEpoch();
bool ReadMiniProgramGuideDone(bool& done);
bool MarkMiniProgramGuideDone(uint32_t epoch);
bool ResetOnboardingProgress();

}  // namespace wzh
#endif  // WZH_ONBOARDING_STORE_H_
