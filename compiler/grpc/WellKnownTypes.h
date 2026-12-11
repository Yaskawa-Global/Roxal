#pragma once

#include <google/protobuf/descriptor_database.h>

#include <memory>

namespace roxal {

// protobuf's well-known types (google/protobuf/*.proto: Empty, Timestamp, ...),
// from the copies compiled into the protobuf library, for proto files that
// import them from folders that don't ship them.
std::unique_ptr<google::protobuf::SimpleDescriptorDatabase> wellKnownProtoTypes();

}
