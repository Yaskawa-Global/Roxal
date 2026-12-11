#pragma once

#ifdef ROXAL_ENABLE_GRPC

#include <google/protobuf/descriptor.h>
#include <google/protobuf/descriptor.pb.h>
#include <google/protobuf/compiler/importer.h>
#include <google/protobuf/descriptor_database.h>
#include <google/protobuf/dynamic_message.h>
#include <google/protobuf/message.h>

#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <memory>
#include <mutex>

#include "Value.h"
#include "Object.h"
#include "GCRoots.h"

class ErrorPrinter;

namespace roxal {

    class ProtoAdapter
    {
    public:
        explicit ProtoAdapter(const std::string& proto_path);
        ~ProtoAdapter();

        std::string getFullMethodName(const std::string& methodName) const;
        std::string getFullMessageName(const std::string& messageName) const;
        std::string getFormattedMethodName(const std::string& methodName) const;
        std::string getMessageNameFromMethod(const std::string& methodName, bool isRequest);

            struct ServiceInfo {
                struct Method {
                    std::string name;
                    std::string inputTypeFullName;
                    std::string outputTypeFullName;
                    bool clientStreaming = false;
                    bool serverStreaming = false;
                };
                std::string name;
                std::string package;
                std::vector<Method> methods;
            };

            // The services of protoFile, once: a file imported again (by a host
            // and then by a program, say) has none, so its service types stay
            // the ones already in its module.
            std::vector<ServiceInfo> addServices(const std::string& protoFile);
        std::vector<Value> allocateObjects(const std::string& protoFile);
        std::vector<Value> allocateObjectsFromFileDesc(const google::protobuf::FileDescriptor* file_desc);
        std::string packageName() const { return m_lastPackage; }
        Value declForFullName(const std::string& fullName) const;

        std::string generateProtocRequest(const std::string& methodName, const Value& arg);
        void generateProtocSubRequest(google::protobuf::Message* msg, ObjectInstance* instance);
        void buildReqField(google::protobuf::Message* msg, const google::protobuf::FieldDescriptor* field, Value& arg);
        void buildRepeatedReqField(google::protobuf::Message* msg, const google::protobuf::FieldDescriptor* field, Value& arg);

        Value generateRoxalResponse(const std::string& methodName, const std::string& response);
        void generateSubResponse(const google::protobuf::Message& msg, ObjectInstance* instance);
        void buildRespField(const google::protobuf::Message& msg, const google::protobuf::FieldDescriptor* field, VariablesMap::MonitoredValue& roxField);
        void buildRepeatedRespField(const google::protobuf::Message& msg, const google::protobuf::FieldDescriptor* field, VariablesMap::MonitoredValue& objField);

        void addProtoSearchPath(const std::string& path);
        bool nameMatch(const std::string& fullName, const std::string& name) const;

        // The decl maps are typed GC roots (TracedMember, v2 phase B) --
        // self-registered for the adapter's lifetime.
        // Release retained Values while the VM object graph is still alive
        // (module unloading, before the shutdown sweep).
        void clearDecls();

    private:
        ObjObjectType* enumTypeFromDescriptor(const google::protobuf::EnumDescriptor* enumDesc) const;
        Value enumValueFromNumber(const google::protobuf::EnumDescriptor* enumDesc, int number) const;

        google::protobuf::compiler::DiskSourceTree m_sourceTree;
        std::unique_ptr<ErrorPrinter> m_errorPrinter;
        // Proto files are read through m_sourceTree, as with protobuf's Importer.
        // A file it doesn't have falls back to m_wellKnownTypes: protobuf's own
        // google/protobuf/*.proto, which few proto folders ship.
        std::unique_ptr<google::protobuf::SimpleDescriptorDatabase> m_wellKnownTypes;
        std::unique_ptr<google::protobuf::compiler::SourceTreeDescriptorDatabase> m_database;
        std::unique_ptr<google::protobuf::DescriptorPool> m_pool;
        std::unique_ptr<google::protobuf::DynamicMessageFactory> m_dynfactory;
        std::vector<const google::protobuf::ServiceDescriptor*> m_serviceList;
        std::unordered_set<std::string> m_filesWithServices;   // the files addServices() has done
        TracedMember<std::unordered_map<std::string, Value>> m_declByFullName;
        TracedMember<std::unordered_map<std::string, Value>> m_declByShortName;
        std::vector<std::string> m_searchPaths;   // canonical, in the order m_sourceTree searches them
        std::string m_lastPackage;
        mutable std::recursive_mutex m_mutex;

        std::string canonicalPath(const std::string& path) const;
        // The name to import a proto file under; empty, with the error logged,
        // when the file can't be imported. Call with m_mutex held.
        std::string importNameFor(const std::string& protoFile);
        void logError(const std::string& errormsg) const;
    };
}

#endif // ROXAL_ENABLE_GRPC
