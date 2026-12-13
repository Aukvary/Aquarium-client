#pragma once

#include "./Actions.hpp"
#include "./AppState.hpp"

namespace Aquarium::State {

[[nodiscard]]
AppState Reduce(AppState state, const Action& action);

} // namespace Aquarium::State
