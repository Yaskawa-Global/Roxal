// A host that imports a proto file itself (VM::importProtoModule), as a prelude
// does, and then runs a program that imports the same file, must leave the
// program one set of types. The compiler imports a file only once, but the
// host's import doesn't go through it, so the gRPC module sees that file twice.
//
// Usage: roxal_grpc_host_import_test PROTO_ROOT (tests/grpc_import).

#include "compiler/Object.h"
#include "compiler/VM.h"
#include "core/Output.h"

#include <iostream>
#include <mutex>
#include <sstream>
#include <string>

namespace {

class CaptureSink final : public roxal::OutputSink {
public:
    roxal::OutputResult emit(const roxal::OutputEventView& event) override
    {
        if (event.kind == roxal::OutputKind::Print) {
            std::lock_guard<std::mutex> lock(mutex_);
            text_.append(event.text);
        }
        return roxal::OutputResult::Accepted;
    }

    std::string take()
    {
        std::lock_guard<std::mutex> lock(mutex_);
        std::string result = std::move(text_);
        text_.clear();
        return result;
    }

private:
    std::mutex mutex_;
    std::string text_;
};

}

int main(int argc, char** argv)
{
    using namespace roxal;

    if (argc != 2) {
        std::cerr << "usage: roxal_grpc_host_import_test PROTO_ROOT\n";
        return 2;
    }
    const std::string root = argv[1];
    const std::string protoFile = root + "/demo/v1/reading.proto";

    int failures = 0;
    auto expect = [&](bool condition, const std::string& description) {
        if (!condition) {
            std::cerr << "FAIL: " << description << '\n';
            ++failures;
        }
    };

    VM& vm = VM::instance();
    CaptureSink sink;
    OutputRouter::setSink(&sink);
    vm.appendModulePaths({ root });

    const ustring serviceName = toUnicodeString("ReadingService");
    Value module;
    {
        ScopedGCMutatorCover cover;   // allocates on this thread, outside execute()
        module = vm.importProtoModule(protoFile);
        const Value service = asModuleType(module)->vars.load(serviceName).value_or(Value::nilVal());
        expect(!service.isNil(), "the host's import defines the file's service");

        const Value again = vm.importProtoModule(protoFile);
        expect(again.isObj() && again.asObj() == module.asObj(),
               "importing the file again gives the same module");
        const Value serviceAgain = asModuleType(module)->vars.load(serviceName).value_or(Value::nilVal());
        expect(serviceAgain.isObj() && service.isObj() && serviceAgain.asObj() == service.asObj(),
               "importing the file again keeps its service type");
    }

    {
        std::stringstream source("import demo.v1.reading\n"
                                 "print(ReadingService == demo.v1.reading.ReadingService)\n");
        ProgramOptions options;
        options.sourceName = "grpc_host_import";
        options.imports = { module };
        expect(vm.executeProgramSync(source, std::move(options)) == ExecutionStatus::OK,
               "the program runs");
    }
    expect(sink.take() == "true\n",
           "the program's own import of the file sees the host's service type");

    VM::shutdownIfConstructed();
    OutputRouter::setSink(nullptr);

    if (failures == 0)
        std::cout << "gRPC host import tests passed\n";
    return failures == 0 ? 0 : 1;
}
