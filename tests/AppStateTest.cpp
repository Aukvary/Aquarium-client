#include "State/AppState.hpp"

#include <gtest/gtest.h>

namespace Aquarium::State::Tests {

TEST(AppStateTest, StartsOnTasksView) {
    const AppState state;
    EXPECT_EQ(state.currentView, ViewType::Tasks);
}

} // namespace Aquarium::State::Tests
