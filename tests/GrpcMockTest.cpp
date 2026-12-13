#include "Grpc/BackendClient.hpp"

#include <gtest/gtest.h>

namespace Aquarium::Grpc::Tests {

TEST(GrpcErrorMappingTest, MapsOkStatus) {
    EXPECT_EQ(MapGrpcStatus(grpc::Status::OK).code, AppErrorCode::OK);
}

} // namespace Aquarium::Grpc::Tests
