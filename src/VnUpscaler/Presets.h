// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "Profiles.h"
#include "ScalingOptions.h"

namespace Vn {

std::vector<Magpie::EffectOption> MakeEffects(const Profile& profile);
bool SupportsExactPartial(Effect effect) noexcept;

}
