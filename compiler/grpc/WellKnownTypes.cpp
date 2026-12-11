#include "WellKnownTypes.h"

// Kept apart from ProtoAdapter.cpp: these headers declare google::protobuf::Value
// and other names that clash with Roxal's there.
#include <google/protobuf/any.pb.h>
#include <google/protobuf/api.pb.h>
#include <google/protobuf/descriptor.pb.h>
#include <google/protobuf/duration.pb.h>
#include <google/protobuf/empty.pb.h>
#include <google/protobuf/field_mask.pb.h>
#include <google/protobuf/source_context.pb.h>
#include <google/protobuf/struct.pb.h>
#include <google/protobuf/timestamp.pb.h>
#include <google/protobuf/type.pb.h>
#include <google/protobuf/wrappers.pb.h>

namespace roxal {

std::unique_ptr<google::protobuf::SimpleDescriptorDatabase> wellKnownProtoTypes()
{
    namespace pb = google::protobuf;

    // A type from each file. Naming it also links the file in when protobuf is
    // linked statically.
    const pb::FileDescriptor* files[] = {
        pb::Any::descriptor()->file(),
        pb::Api::descriptor()->file(),
        pb::DescriptorProto::descriptor()->file(),
        pb::Duration::descriptor()->file(),
        pb::Empty::descriptor()->file(),
        pb::FieldMask::descriptor()->file(),
        pb::SourceContext::descriptor()->file(),
        pb::Struct::descriptor()->file(),
        pb::Timestamp::descriptor()->file(),
        pb::Type::descriptor()->file(),
        pb::DoubleValue::descriptor()->file(),
    };
    auto database = std::make_unique<pb::SimpleDescriptorDatabase>();
    for (const pb::FileDescriptor* file : files) {
        pb::FileDescriptorProto proto;
        file->CopyTo(&proto);
        database->Add(proto);
    }
    return database;
}

}
