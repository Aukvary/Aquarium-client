#include "Config/ConfigManager.hpp"
#include "Grpc/BackendClient.hpp"
#include "UI/MainScreen.hpp"

#include <cstdlib>
#include <ranges>
#include <span>
#include <string_view>

int main(int argc, char* argv[]) {
    using Aquarium::Config::ConfigManager;
    using Aquarium::Grpc::BackendClient;
    using Aquarium::UI::MainScreen;

    ConfigManager configManager;
    configManager.Load();
    if (argc > 0) {
        std::span<char*> args_s(argv, static_cast<std::size_t>(argc));
        configManager.HandleArgs(
            args_s | std::ranges::views::drop(1) |
            std::ranges::views::transform(
                [](char* raw) -> std::string_view { return raw; }));
    }

    MainScreen mainScreen(configManager);
    mainScreen.Run();

    return 0;
}
