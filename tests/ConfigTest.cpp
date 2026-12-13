#include "Config/ConfigManager.hpp"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

namespace Aquarium::Config::Tests {

TEST(ConfigTest, PreservesActiveServer) {
    ClientConfig config;
    config.activeServer = "localhost:50051";

    const nlohmann::json json = config;
    EXPECT_EQ(json.get<ClientConfig>().activeServer, config.activeServer);
}

} // namespace Aquarium::Config::Tests
