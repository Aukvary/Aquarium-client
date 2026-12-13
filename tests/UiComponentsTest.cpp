#include "State/AppState.hpp"
#include "UI/Components/TaskDetailsPane.hpp"

#include <ftxui/screen/screen.hpp>
#include <gtest/gtest.h>
#include <string>

namespace Aquarium::UI::Tests {

using namespace ftxui;

TEST(UiComponentsTest, TaskDetailsPaneEmptyState) {
    State::AppState state;

    auto comp = Components::CreateTaskDetailsPane(state);
    auto elem = comp->Render();
    auto screen = Screen::Create(Dimension::Fixed(60), Dimension::Fixed(10));
    Render(screen, elem);
    std::string rendered = screen.ToString();

    EXPECT_NE(rendered.find("Select a task from the list"), std::string::npos);
}

} // namespace Aquarium::UI::Tests
