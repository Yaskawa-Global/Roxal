#ifdef ROXAL_ENABLE_GRPC

#include "ProtoAdapter.h"
#include "VM.h"
#include "WellKnownTypes.h"

#include <google/protobuf/text_format.h>
#include <google/protobuf/io/coded_stream.h>
#include <google/protobuf/io/tokenizer.h>
#include <google/protobuf/io/zero_copy_stream_impl.h>
#include <google/protobuf/compiler/parser.h>
#include <google/protobuf/descriptor.pb.h>

#include <algorithm>
#include <memory>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <stdexcept>

using namespace google::protobuf;
using namespace google::protobuf::io;
using namespace google::protobuf::compiler;

class ErrorPrinter : public MultiFileErrorCollector {
public:
    ErrorPrinter() = default;

    void AddError(const std::string& filename, int line, int column,
                  const std::string& message) override {
        std::string errorMsg = "Error in " + filename + " at line " +
                               std::to_string(line) + " and column " +
                               std::to_string(column) + ": " + message;
        roxal::VM::emitDiagnostic(errorMsg, roxal::OutputSeverity::Error,
                                  "grpc.proto");
    }

    void AddWarning(const std::string& filename, int line, int column,
                    const std::string& message) override {
        roxal::VM::emitDiagnostic(
            "warning " + filename + " " + std::to_string(line) + " " +
                std::to_string(column) + " " + message,
            roxal::OutputSeverity::Warning, "grpc.proto");
    }
};

using namespace roxal;

namespace {

class SilentErrorCollector : public ErrorCollector {
public:
    void AddError(int, ColumnNumber, const std::string&) override {}
};

// The package a proto file declares: "" when it declares none, or when it
// can't be read or parsed (importing it reports why).
std::string protoPackage(const std::string& diskFile)
{
    std::ifstream in(diskFile);
    if (!in)
        return {};
    IstreamInputStream input(&in);
    SilentErrorCollector errors;
    Tokenizer tokenizer(&input, &errors);
    Parser parser;
    parser.RecordErrorsTo(&errors);
    FileDescriptorProto file;
    return parser.Parse(&tokenizer, &file) ? file.package() : std::string {};
}

} // namespace

ProtoAdapter::ProtoAdapter(const std::string& proto_path)
{
    if (!proto_path.empty())
        addProtoSearchPath(proto_path);

    m_errorPrinter = std::unique_ptr<ErrorPrinter>(new ErrorPrinter());
    // As protobuf's Importer sets them up, with the well-known types as a fallback.
    m_wellKnownTypes = wellKnownProtoTypes();
    m_database = std::make_unique<SourceTreeDescriptorDatabase>(&m_sourceTree, m_wellKnownTypes.get());
    m_pool = std::make_unique<DescriptorPool>(m_database.get(), m_database->GetValidationErrorCollector());
    m_pool->EnforceWeakDependencies(true);
    m_database->RecordErrorsTo(m_errorPrinter.get());
    m_dynfactory = std::unique_ptr<DynamicMessageFactory>(new DynamicMessageFactory());
}

ProtoAdapter::~ProtoAdapter() = default;

std::string ProtoAdapter::canonicalPath(const std::string& path) const
{
    try {
        return std::filesystem::weakly_canonical(path).string();
    } catch (...) {
        return path;
    }
}

void ProtoAdapter::addProtoSearchPath(const std::string& path)
{
    std::lock_guard<std::recursive_mutex> lk(m_mutex);
    if (path.empty())
        return;

    auto canonical = canonicalPath(path);
    if (canonical.empty())
        return;

    if (std::find(m_searchPaths.begin(), m_searchPaths.end(), canonical) == m_searchPaths.end()) {
        m_searchPaths.push_back(canonical);
        m_sourceTree.MapPath("", canonical);
    }
}

// The descriptor pool knows a file only by the name it was imported under, so
// that must be the name other proto files import it by: its path relative to a
// search path ("rcs/v1/timestamp.proto"), as with protoc's -I. Importing it by
// another name as well would define its symbols twice.
//
// Search paths can nest (a Roxal module folder holding a proto tree), giving a
// file several names. Then the name whose folders match the file's package
// (rcs.v1 -> rcs/v1/) wins, as protobuf's style guide lays files out; failing
// that, the name from the first search path. A file outside every search path
// has its own folder added, and is imported by its bare name.
std::string ProtoAdapter::importNameFor(const std::string& protoFile)
{
    const std::string diskFile = canonicalPath(protoFile);
    const std::filesystem::path disk(diskFile);

    std::vector<std::string> names;   // in search order
    for (const auto& root : m_searchPaths) {
        const auto relative = disk.lexically_relative(root);
        if (!relative.empty() && *relative.begin() != "..")
            names.push_back(relative.generic_string());
    }
    if (names.empty()) {
        if (disk.has_parent_path())
            addProtoSearchPath(disk.parent_path().string());
        return disk.filename().string();
    }

    std::string name = names.front();
    if (names.size() > 1) {
        std::string packageFolder = protoPackage(diskFile);
        std::replace(packageFolder.begin(), packageFolder.end(), '.', '/');
        for (const auto& candidate : names) {
            if (std::filesystem::path(candidate).parent_path().generic_string() == packageFolder) {
                name = candidate;
                break;
            }
        }
    }

    // An earlier search path may hold another file under the same name, which
    // importing the name would load instead.
    std::string found;
    if (m_sourceTree.VirtualFileToDiskFile(name, &found) && canonicalPath(found) != diskFile) {
        logError("Proto file " + diskFile + " is shadowed by " + found
                 + ", found first on the proto search path as " + name);
        return {};
    }
    return name;
}


std::string ProtoAdapter::getFullMethodName(const std::string& methodName) const
{
    std::lock_guard<std::recursive_mutex> lk(m_mutex);
    for (const auto* service : m_serviceList) {
        if (!service) continue;
        for (int j = 0; j < service->method_count(); j++) {
            const auto* methodDesc = service->method(j);
            if (nameMatch(methodDesc->full_name(), methodName))
                return methodDesc->full_name();
        }
    }
    logError("Cannot find full method name for " + methodName);
    return "";
}

//--- RPC Methods ---//

std::string ProtoAdapter::getFullMessageName(const std::string& message) const
{
    std::lock_guard<std::recursive_mutex> lk(m_mutex);
    for (const auto* service : m_serviceList) {
        if (!service) continue;
        const auto* fileDesc = service->file();

        for (int j = 0; j < fileDesc->message_type_count(); j++) {
            const auto* desc = fileDesc->message_type(j);

            if (nameMatch(desc->full_name(), message))
                return desc->full_name();
        }
    }

    logError("Cannot find full message name for " + message);
    return "";
}


std::string ProtoAdapter::getFormattedMethodName(const std::string& methodName) const
{
    std::string fullName = getFullMethodName(methodName);
    size_t last_dot = fullName.find_last_of('.');
    if (last_dot != std::string::npos) {
        fullName[last_dot] = '/';
    }
    fullName.insert(fullName.begin(), '/');
    return fullName;
}

std::string ProtoAdapter::getMessageNameFromMethod(const std::string& methodName, bool isRequest)
{
    std::lock_guard<std::recursive_mutex> lk(m_mutex);
    std::string fullName = getFullMethodName(methodName);
    const DescriptorPool* pool = m_pool.get();

    const auto* method = pool->FindMethodByName(fullName);

    if (!method) {
        logError("Method not found: " + methodName);
        return "";
    }

    return isRequest ? method->input_type()->full_name() : method->output_type()->full_name();
}


std::vector<Value> ProtoAdapter::allocateObjects(const std::string& protoFile)
{
    std::lock_guard<std::recursive_mutex> lk(m_mutex);

    std::vector<Value> objects;
    const std::string importName = importNameFor(protoFile);
    if (importName.empty())
        return objects;

    auto* file_desc = m_pool->FindFileByName(importName);

    if (!file_desc) {
        logError("Unable to import proto file: " + protoFile);
        return objects;
    }

    // Process dependencies first (imported proto files)
    for (int d = 0; d < file_desc->dependency_count(); ++d) {
        const auto* depFile = file_desc->dependency(d);
        if (depFile) {
            // Recursively allocate objects from dependency (if not already processed)
            // Use file name as marker since multiple files can share same package
            std::string depFileName = depFile->name();
            std::string processedKey = "_file_processed:" + depFileName;
            if (m_declByFullName->find(processedKey) == m_declByFullName->end()) {
                // Mark as processed to avoid infinite recursion
                (*m_declByFullName)[processedKey] = Value::nilVal();
                auto depObjects = allocateObjectsFromFileDesc(depFile);
                objects.insert(objects.end(), depObjects.begin(), depObjects.end());
            }
        }
    }

    m_lastPackage = file_desc->package();

    // Use helper to register types from this file
    auto mainObjects = allocateObjectsFromFileDesc(file_desc);
    objects.insert(objects.end(), mainObjects.begin(), mainObjects.end());

    return objects;
}

std::vector<Value> ProtoAdapter::allocateObjectsFromFileDesc(const google::protobuf::FileDescriptor* file_desc)
{
    std::vector<Value> objects;

    if (!file_desc)
        return objects;

    // topLevel: an enum of the file, which is a name of the module.  An enum
    // declared inside a message is known only through that message's type.
    auto registerEnum = [&](const EnumDescriptor* enumDesc, bool topLevel) {
        if (!enumDesc)
            return;

        // Skip if already registered
        if (m_declByFullName->find(enumDesc->full_name()) != m_declByFullName->end())
            return;

        Value declVal = Value::objectTypeVal(toUnicodeString(enumDesc->name()), false, false, true);
        ObjObjectType* enumObj = asObjectType(declVal);

        for (int v = 0; v < enumDesc->value_count(); ++v) {
            const auto* valueDesc = enumDesc->value(v);
            ustring labelName = toUnicodeString(valueDesc->name());
            int number = valueDesc->number();
            if (number < std::numeric_limits<int16_t>::min() || number > std::numeric_limits<int16_t>::max()) {
                throw std::runtime_error("Enum value '" + valueDesc->name() + "' in " + enumDesc->full_name() +
                                         " is out of range for Roxal enums.");
            }
            Value enumValue = Value::enumVal(static_cast<int16_t>(number), enumObj->enumTypeId);
            enumObj->enumLabelValues[labelName.hashCode()] = std::make_pair(labelName, enumValue);
        }

        m_declByFullName->emplace(enumDesc->full_name(), declVal);
        if (topLevel) {
            m_declByShortName->emplace(enumDesc->name(), declVal);
            objects.push_back(declVal);
        }
    };

    for (int e = 0; e < file_desc->enum_type_count(); ++e)
        registerEnum(file_desc->enum_type(e), true);

    // A message's type, with the enums and messages declared inside it as its
    // nested types: Outer.Inner, Outer.Kind.KIND_A.  A nested type is known
    // only through its parent, so two messages can each have a Status.
    std::function<Value(const Descriptor*, bool)> registerMessage = [&](const Descriptor* msgDesc, bool topLevel) -> Value {
        // Skip if already registered
        if (auto it = m_declByFullName->find(msgDesc->full_name()); it != m_declByFullName->end())
            return it->second;

        // Before the fields, which look their enums up.
        for (int e = 0; e < msgDesc->enum_type_count(); ++e)
            registerEnum(msgDesc->enum_type(e), false);

        Value declVal = Value::objectTypeVal(toUnicodeString(msgDesc->name()), false);
        ObjObjectType* obj = asObjectType(declVal);
        // Before the nested messages, one of which may have a field of this type.
        m_declByFullName->emplace(msgDesc->full_name(), declVal);

        auto nest = [&](const std::string& name, const Value& type) {
            ObjObjectType::NestedType nestedType;
            nestedType.name = toUnicodeString(name);
            nestedType.type = type;
            obj->nestedTypes[nestedType.name.hashCode()] = nestedType;
        };
        for (int e = 0; e < msgDesc->enum_type_count(); ++e) {
            Value enumDecl = declForFullName(msgDesc->enum_type(e)->full_name());
            if (!enumDecl.isNil())
                nest(msgDesc->enum_type(e)->name(), enumDecl);
        }
        for (int n = 0; n < msgDesc->nested_type_count(); ++n) {
            const Descriptor* nested = msgDesc->nested_type(n);
            if (nested->options().map_entry())
                continue;   // the entry type protoc makes up for a map field
            nest(nested->name(), registerMessage(nested, false));
        }

        for (int f = 0; f < msgDesc->field_count(); f++) {
            const auto* field = msgDesc->field(f);
            ObjObjectType::Property prop;
            prop.name = toUnicodeString(field->name());
            prop.ownerType = declVal.weakRef();

            Value def;
            switch(field->cpp_type()) {
                case FieldDescriptor::CPPTYPE_BOOL:
                    prop.type = Value::typeSpecVal(ValueType::Bool);
                    def = defaultValue(ValueType::Bool);
                    break;
                case FieldDescriptor::CPPTYPE_DOUBLE:
                case FieldDescriptor::CPPTYPE_FLOAT:
                    prop.type = Value::typeSpecVal(ValueType::Real);
                    def = defaultValue(ValueType::Real);
                    break;
                case FieldDescriptor::CPPTYPE_UINT32:
                case FieldDescriptor::CPPTYPE_UINT64:
                case FieldDescriptor::CPPTYPE_INT32:
                case FieldDescriptor::CPPTYPE_INT64:
                case FieldDescriptor::CPPTYPE_ENUM:
                {
                    if (field->cpp_type() == FieldDescriptor::CPPTYPE_ENUM) {
                        Value enumDecl = declForFullName(field->enum_type()->full_name());
                        if (!enumDecl.isNil() && isEnumType(enumDecl)) {
                            prop.type = enumDecl;
                            const EnumValueDescriptor* defaultDesc = field->default_value_enum();
                            int defaultNumber = defaultDesc ? defaultDesc->number() : 0;
                            def = enumValueFromNumber(field->enum_type(), defaultNumber);
                        } else {
                            prop.type = Value::typeSpecVal(ValueType::Enum);
                            def = defaultValue(ValueType::Int);
                        }
                    } else {
                        prop.type = Value::typeSpecVal(ValueType::Int);
                        def = defaultValue(ValueType::Int);
                    }
                    break;
                }
                case FieldDescriptor::CPPTYPE_MESSAGE:
                    prop.type = Value::nilVal();
                    def = defaultValue(ValueType::Nil);
                    break;
                case FieldDescriptor::CPPTYPE_STRING:
                    prop.type = Value::typeSpecVal(ValueType::String);
                    def = defaultValue(ValueType::String);
                    break;
                default:
                    prop.type = Value::nilVal();
                    def = defaultValue(ValueType::Nil);
                    break;
            }

            if (field->is_repeated()) {
                prop.type = Value::typeSpecVal(ValueType::List);
                def = Value::listVal();
            }

            prop.initialValue = def;

            auto hash = prop.name.hashCode();
            obj->properties.emplace(hash, prop);
            obj->propertyOrder.push_back(hash);
        }

        if (topLevel) {
            m_declByShortName->emplace(msgDesc->name(), declVal);
            objects.push_back(declVal);
        }
        return declVal;
    };

    for (int i = 0; i < file_desc->message_type_count(); i++)
        registerMessage(file_desc->message_type(i), true);

    return objects;
}


std::vector<ProtoAdapter::ServiceInfo> ProtoAdapter::addServices(const std::string& protoFile)
{
    std::lock_guard<std::recursive_mutex> lk(m_mutex);

    std::vector<ServiceInfo> services;
    const std::string importName = importNameFor(protoFile);
    if (importName.empty())
        return services;

    auto* file_desc = m_pool->FindFileByName(importName);

    if (!file_desc) {
        logError("Unable to import proto file: " + protoFile);
        return services;
    }

    m_lastPackage = file_desc->package();

    if (!m_filesWithServices.insert(file_desc->name()).second)
        return services;

    for (int i = 0; i < file_desc->service_count(); i++) {
        auto* service = file_desc->service(i);
        m_serviceList.push_back(service);
        ServiceInfo info;
        info.name = service->name();
        info.package = file_desc->package();
        for (int j = 0; j < service->method_count(); j++) {
            auto* methodDesc = service->method(j);
            ServiceInfo::Method m;
            m.name = methodDesc->name();
            m.inputTypeFullName = methodDesc->input_type()->full_name();
            m.outputTypeFullName = methodDesc->output_type()->full_name();
            m.clientStreaming = methodDesc->client_streaming();
            m.serverStreaming = methodDesc->server_streaming();
            info.methods.push_back(std::move(m));
        }
        services.push_back(std::move(info));
    }

    return services;
}


std::string ProtoAdapter::generateProtocRequest(const std::string& methodName, const Value& arg)
{
    std::string message = getMessageNameFromMethod(methodName, true);
    std::lock_guard<std::recursive_mutex> lk(m_mutex);
    auto* desc = m_pool->FindMessageTypeByName(message);
    if (!desc)
        throw std::runtime_error("generateProtocRequest() - unknown request type for " + methodName);

    std::unique_ptr<Message> msg(m_dynfactory->GetPrototype(desc)->New());
    if (!isObjectInstance(arg))
        throw std::runtime_error("generateProtocRequest() - expected arg to be request message instance of type "+message);
    ObjectInstance* instance = asObjectInstance(arg);
    generateProtocSubRequest(msg.get(), instance);

    std::string serialized;
    if(!msg->SerializeToString(&serialized))
        throw std::runtime_error("generateProtocRequest() - Unable to serialize message");

    return serialized;
}


void ProtoAdapter::generateProtocSubRequest(Message* msg, ObjectInstance* instance)
{
    auto* desc = msg->GetDescriptor();

    for (int i = 0; i < desc->field_count(); i++) {
        auto* field = desc->field(i);
        int32_t hash = toUnicodeString(field->name()).hashCode();
        auto it = instance->findProperty(hash);
        Value v = it ? it->value : Value::nilVal();

        if (field->is_repeated())
            buildRepeatedReqField(msg, field, v);
        else
            buildReqField(msg, field, v);
    }
}

void ProtoAdapter::buildReqField(Message* msg, const FieldDescriptor* field, Value& v)
{
    auto* refl = msg->GetReflection();
    switch(field->cpp_type())
    {
        case FieldDescriptor::CPPTYPE_BOOL:
            refl->SetBool(msg, field, v.asBool());
            break;

        case FieldDescriptor::CPPTYPE_DOUBLE:
            refl->SetDouble(msg, field, v.asReal());
            break;

        case FieldDescriptor::CPPTYPE_ENUM: {
            int enumValue = v.isEnum() ? static_cast<int>(v.asEnum()) : v.asInt();
            refl->SetEnumValue(msg, field, enumValue);
            break;
        }

        case FieldDescriptor::CPPTYPE_FLOAT:
            refl->SetFloat(msg, field, v.asReal());
            break;

        case FieldDescriptor::CPPTYPE_INT32:
            refl->SetInt32(msg, field, v.asInt());
            break;

        case FieldDescriptor::CPPTYPE_INT64:
            refl->SetInt64(msg, field, v.asInt());
            break;

        case FieldDescriptor::CPPTYPE_UINT32:
            refl->SetUInt32(msg, field, v.asInt());
            break;

        case FieldDescriptor::CPPTYPE_UINT64:
            refl->SetUInt64(msg, field, v.asInt());
            break;

        case FieldDescriptor::CPPTYPE_STRING:
            refl->SetString(msg, field, toUTF8StdString(asStringObj(v)->s));
            break;

        case FieldDescriptor::CPPTYPE_MESSAGE:
        {
            if (v.isNil())
                break;
            if (!isObjectInstance(v))
                throw std::invalid_argument("Expected object instance for message field "+field->name());
            Message* innerMsg = refl->MutableMessage(msg, field);
            generateProtocSubRequest(innerMsg, asObjectInstance(v));
        }
        break;

        default:
            throw std::runtime_error("Unimplemented/Unsupported data type in buildReqField");
    }
}

void ProtoAdapter::buildRepeatedReqField(Message* msg, const FieldDescriptor* field, Value& arg)
{
    if (!isList(arg))
        throw std::invalid_argument("Expected list for repeated field " + field->name());

    ObjList* list = asList(arg);
    auto* refl = msg->GetReflection();

    auto values = list->getElements();
    for (const auto& val : values) {
        switch(field->cpp_type())
        {
            case FieldDescriptor::CPPTYPE_BOOL:
                refl->AddBool(msg, field, val.asBool());
                break;

            case FieldDescriptor::CPPTYPE_DOUBLE:
                refl->AddDouble(msg, field, val.asReal());
                break;

            case FieldDescriptor::CPPTYPE_ENUM: {
                int enumValue = val.isEnum() ? static_cast<int>(val.asEnum()) : val.asInt();
                refl->AddEnumValue(msg, field, enumValue);
                break;
            }

            case FieldDescriptor::CPPTYPE_FLOAT:
                refl->AddFloat(msg, field, val.asReal());
                break;

            case FieldDescriptor::CPPTYPE_INT32:
                refl->AddInt32(msg, field, val.asInt());
                break;

            case FieldDescriptor::CPPTYPE_INT64:
                refl->AddInt64(msg, field, val.asInt());
                break;

            case FieldDescriptor::CPPTYPE_UINT32:
                refl->AddUInt32(msg, field, val.asInt());
                break;

            case FieldDescriptor::CPPTYPE_UINT64:
                refl->AddUInt64(msg, field, val.asInt());
                break;

            case FieldDescriptor::CPPTYPE_STRING:
                refl->AddString(msg, field, toUTF8StdString(asStringObj(val)->s));
                break;

            case FieldDescriptor::CPPTYPE_MESSAGE:
            {
                if (val.isNil())
                    break;
                if (!isObjectInstance(val))
                    throw std::invalid_argument("Expected object instance for message field "+field->name());
                Message* innermsg = refl->AddMessage(msg, field);
                generateProtocSubRequest(innermsg, asObjectInstance(val));
            }
            break;

            default:
                throw std::runtime_error("Unimplemented/Unsupported data type in buildRepeatedReqField");
        }
    }
}


Value ProtoAdapter::generateRoxalResponse(const std::string& methodName, const std::string& response)
{
    std::string message = getMessageNameFromMethod(methodName, false);
    std::lock_guard<std::recursive_mutex> lk(m_mutex);
    auto* desc = m_pool->FindMessageTypeByName(message);
    if (!desc) {
        logError("Could not find response descriptor for " + methodName);
        return Value::nilVal();
    }

    std::unique_ptr<Message> msg(m_dynfactory->GetPrototype(desc)->New());

    if(!msg->ParseFromArray(response.data(), static_cast<int>(response.size()))) {
        VM::emitDiagnostic("Could not parse response for method " + methodName,
                           OutputSeverity::Error, "grpc.response");
        return Value::nilVal();
    }

    Value declVal = declForFullName(desc->full_name());
    if (declVal.isNil()) {
        // No Roxal declaration for this message type.  Happens when a streamed
        // response arrives during shutdown, after clearDecls() has torn down the
        // declaration maps.  Log and drop rather than throw: this runs on a
        // background stream-reader thread where an uncaught exception would
        // std::terminate the process.
        logError("No declaration for message type " + desc->full_name());
        return Value::nilVal();
    }

    Value instanceVal = Value::objectInstanceVal(declVal);
    ObjectInstance* instance = asObjectInstance(instanceVal);

    generateSubResponse(*msg, instance);
    return instanceVal;
}


void ProtoAdapter::generateSubResponse(const Message& msg, ObjectInstance* instance)
{
    auto* desc = msg.GetDescriptor();
    auto* refl = msg.GetReflection();

    for (int i = 0; i < desc->field_count(); i++) {
        auto* field = desc->field(i);
        int32_t hash = toUnicodeString(field->name()).hashCode();
        auto& slot = instance->propertySlot(hash);

        if (field->is_repeated())
            buildRepeatedRespField(msg, field, slot);
        else
            buildRespField(msg, field, slot);
    }
}


void ProtoAdapter::buildRespField(const Message& msg, const FieldDescriptor* field, VariablesMap::MonitoredValue& roxField)
{
    auto* refl = msg.GetReflection();

    switch (field->cpp_type())
    {
        case FieldDescriptor::CPPTYPE_INT32:
            roxField.assign(Value::intVal(refl->GetInt32(msg, field)));
            break;

        case FieldDescriptor::CPPTYPE_INT64:
            roxField.assign(Value::intVal(refl->GetInt64(msg, field)));
            break;

        case FieldDescriptor::CPPTYPE_UINT64:
        {
            uint64_t raw = refl->GetUInt64(msg, field);
            roxField.assign(Value::intVal(static_cast<int64_t>(raw)));
        }
            break;

        case FieldDescriptor::CPPTYPE_UINT32:
            roxField.assign(Value::intVal(static_cast<int64_t>(refl->GetUInt32(msg, field))));
            break;

        case FieldDescriptor::CPPTYPE_DOUBLE:
            roxField.assign(Value::realVal(refl->GetDouble(msg, field)));
            break;

        case FieldDescriptor::CPPTYPE_FLOAT:
            roxField.assign(Value::realVal(refl->GetFloat(msg, field)));
            break;

        case FieldDescriptor::CPPTYPE_BOOL:
            roxField.assign(Value::boolVal(refl->GetBool(msg, field)));
            break;

        case FieldDescriptor::CPPTYPE_ENUM:
        {
            int enumNumber = refl->GetEnumValue(msg, field);
            roxField.assign(enumValueFromNumber(field->enum_type(), enumNumber));
        }
        break;

        case FieldDescriptor::CPPTYPE_STRING:
            roxField.assign(Value::stringVal(toUnicodeString(refl->GetString(msg, field))));
            break;

        case FieldDescriptor::CPPTYPE_MESSAGE:
        {
            // A message field that the sender didn't set is nil, as it is in
            // a message built here.  So the member of a oneof that is set is
            // the one that isn't nil.
            if (!refl->HasField(msg, field)) {
                roxField.assign(Value::nilVal());
                break;
            }
            Value declVal = declForFullName(field->message_type()->full_name());
            if (declVal.isNil()) {
                VM::emitDiagnostic(
                    "DEBUG: declForFullName returned nil for: " +
                        field->message_type()->full_name(),
                    OutputSeverity::Debug, "grpc.response");
                roxField.assign(Value::nilVal());
                break;
            }

            Value instVal = Value::objectInstanceVal(declVal);
            generateSubResponse(refl->GetMessage(msg, field), asObjectInstance(instVal));
            roxField.assign(instVal);
        }
        break;

        default:
        {
            VM::emitDiagnostic("Undefined message type for field " + field->name(),
                               OutputSeverity::Error, "grpc.response");
            roxField.assign(Value::nilVal());
        }
        break;
    }
}

void ProtoAdapter::buildRepeatedRespField(const Message& msg, const FieldDescriptor* field, VariablesMap::MonitoredValue& objField)
{
    auto* refl = msg.GetReflection();
    Value listVal = Value::listVal();
    ObjList* list = asList(listVal);

    switch (field->cpp_type())
    {
        case FieldDescriptor::CPPTYPE_INT32:
        {
            for (int i = 0; i < refl->FieldSize(msg, field); i++)
                list->append(Value::intVal(refl->GetRepeatedInt32(msg, field, i)));
        }
        break;

        case FieldDescriptor::CPPTYPE_INT64:
        {
            for (int i = 0; i < refl->FieldSize(msg, field); i++)
                list->append(Value::intVal(refl->GetRepeatedInt64(msg, field, i)));
        }
        break;

        case FieldDescriptor::CPPTYPE_UINT32:
        {
            for (int i = 0; i < refl->FieldSize(msg, field); i++)
                list->append(Value::intVal(static_cast<int64_t>(refl->GetRepeatedUInt32(msg, field, i))));
        }
        break;

        case FieldDescriptor::CPPTYPE_UINT64:
        {
            for (int i = 0; i < refl->FieldSize(msg, field); i++) {
                uint64_t raw = refl->GetRepeatedUInt64(msg, field, i);
                list->append(Value::intVal(static_cast<int64_t>(raw)));
            }
        }
        break;

        case FieldDescriptor::CPPTYPE_BOOL:
        {
            for (int i = 0; i < refl->FieldSize(msg, field); i++)
                list->append(Value::boolVal(refl->GetRepeatedBool(msg, field, i)));
        }
        break;

        case FieldDescriptor::CPPTYPE_ENUM:
        {
            for (int i = 0; i < refl->FieldSize(msg, field); i++) {
                int enumNumber = refl->GetRepeatedEnumValue(msg, field, i);
                list->append(enumValueFromNumber(field->enum_type(), enumNumber));
            }
        }
        break;

        case FieldDescriptor::CPPTYPE_FLOAT:
        {
            for (int i = 0; i < refl->FieldSize(msg, field); i++)
                list->append(Value::realVal(refl->GetRepeatedFloat(msg, field, i)));
        }
        break;

        case FieldDescriptor::CPPTYPE_DOUBLE:
        {
            for (int i = 0; i < refl->FieldSize(msg, field); i++)
                list->append(Value::realVal(refl->GetRepeatedDouble(msg, field, i)));
        }
        break;

        case FieldDescriptor::CPPTYPE_STRING:
        {
            for (int i = 0; i < refl->FieldSize(msg, field); i++)
                list->append(Value::stringVal(toUnicodeString(refl->GetRepeatedString(msg, field, i))));
        }
        break;

        case FieldDescriptor::CPPTYPE_MESSAGE:
        {
            Value declVal = declForFullName(field->message_type()->full_name());
            if (declVal.isNil()) {
                objField.assign(Value::nilVal());
                return;
            }

            for (int i = 0; i < refl->FieldSize(msg, field); i++) {
                Value instVal = Value::objectInstanceVal(declVal);
                generateSubResponse(refl->GetRepeatedMessage(msg, field, i), asObjectInstance(instVal));
                list->append(instVal);
            }
        }
        break;

        default:
        {
            VM::emitDiagnostic(
                "Undefined message type " + std::to_string(field->cpp_type()) +
                    " for repeated field " + field->name(),
                OutputSeverity::Error, "grpc.response");
            list->append(Value::nilVal());
        }
        break;
    }

    objField.assign(listVal);
}

ObjObjectType* ProtoAdapter::enumTypeFromDescriptor(const EnumDescriptor* enumDesc) const
{
    if (!enumDesc)
        return nullptr;

    Value declVal = declForFullName(enumDesc->full_name());
    if (declVal.isNil() || !isEnumType(declVal))
        return nullptr;

    return asObjectType(declVal);
}

Value ProtoAdapter::enumValueFromNumber(const EnumDescriptor* enumDesc, int number) const
{
    if (!enumDesc)
        return Value::intVal(number);

    ObjObjectType* enumType = enumTypeFromDescriptor(enumDesc);
    if (!enumType)
        return Value::intVal(number);

    if (number < std::numeric_limits<int16_t>::min() ||
        number > std::numeric_limits<int16_t>::max()) {
        throw std::runtime_error(
            "Enum value out of range when constructing '" + enumDesc->full_name() + "'");
    }

    return Value::enumVal(static_cast<int16_t>(number), enumType->enumTypeId);
}


bool ProtoAdapter::nameMatch(const std::string& fullName, const std::string& name) const
{
    if (fullName == name)
        return true;
    auto pos = fullName.find_last_of('.');
    if (pos != std::string::npos) {
        std::string shortName = fullName.substr(pos + 1);
        return shortName == name;
    }
    return false;
}

Value ProtoAdapter::declForFullName(const std::string& fullName) const
{
    // Guarded for the same reason as clearDecls(): a server-streaming
    // reader thread decodes responses through here, concurrently with
    // whatever the main thread is doing to the decl maps.
    std::lock_guard<std::recursive_mutex> lk(m_mutex);
    auto it = m_declByFullName->find(fullName);
    if (it != m_declByFullName->end())
        return it->second;
    auto pos = fullName.find_last_of('.');
    if (pos != std::string::npos) {
        std::string shortName = fullName.substr(pos + 1);
        auto sit = m_declByShortName->find(shortName);
        if (sit != m_declByShortName->end())
            return sit->second;
    }
    return Value::nilVal();
}


void ProtoAdapter::logError(const std::string& errormsg) const
{
    VM::emitDiagnostic(errormsg, OutputSeverity::Error, "grpc");
}

void ProtoAdapter::clearDecls()
{
    // MUST hold m_mutex.  generateRoxalResponse() takes the lock for the
    // whole of a response decode, and that decode reaches the decl maps
    // via declForFullName().  Server-streaming calls run that decode on a
    // reader thread, so clearing the maps unguarded races a live decode
    // and corrupts the hashtable mid-lookup -- seen as a SIGSEGV in
    // _M_find_before_node when a client with an open stream exits.
    std::lock_guard<std::recursive_mutex> lk(m_mutex);
    m_declByFullName->clear();
    m_declByShortName->clear();
    m_filesWithServices.clear();
}

#endif // ROXAL_ENABLE_GRPC
