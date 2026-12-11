#include <functional>
#include <time.h>
#include <math.h>
#include <chrono>
#include <thread>
#include <utility>
#include <memory>
#include <iomanip>
#include <sstream>
#include <algorithm>
#include <filesystem>
#include <mutex>
#include <vector>
#include <map>
#include <unordered_set>
#include <unordered_map>
#include <system_error>
#if defined(_WIN32)
#include <windows.h>
#endif
#include <dlfcn.h>

#include <core/json5.h>


#include "ASTGenerator.h"
#include "ASTGraphviz.h"
#include "RoxalCompiler.h"
#include "dataflow/Signal.h"
#include "dataflow/DataflowEngine.h"
#include "dataflow/FuncNode.h"

#include <core/TimePoint.h>
#include "VM.h"
#include "debug/StopCoordinator.h"
#include "debug/ValueRender.h"
#include "debug/ModuleDebugIndex.h"
#include "debug/BreakpointManager.h"
// VM.h forward-declares the optional modules rather than including them, so the
// TUs that instantiate or call into one pull in the real headers here.
#ifdef ROXAL_ENABLE_FILEIO
#include "ModuleFileIO.h"
#endif
#ifdef ROXAL_ENABLE_GRPC
#include "ModuleGrpc.h"
#endif
#ifdef ROXAL_ENABLE_DDS
#include "dds/ModuleDDS.h"
#endif
#ifdef ROXAL_ENABLE_REGEX
#include "ModuleRegex.h"
#endif
#include "ModuleDebug.h"
#ifdef ROXAL_ENABLE_INSPECT
#include "ModuleInspect.h"
#endif
#ifdef ROXAL_ENABLE_SOCKET
#include "ModuleSocket.h"
#endif
#ifdef ROXAL_ENABLE_AI_NN
#include "ModuleNN.h"
#endif
#ifdef ROXAL_ENABLE_MEDIA
#include "ModuleMedia.h"
#endif
#ifdef __EMSCRIPTEN__
#include "web/ModuleDom.h"
#endif
#ifdef ROXAL_ENABLE_WEB
#include "web/ModuleWeb.h"
#endif
#include "Object.h"
#include "OverloadResolver.h"
#ifdef ROXAL_COMPUTE_SERVER
#include "ComputeConnection.h"
#endif
#ifdef ROXAL_ENABLE_FFI
#include "FFI.h"
#endif
#include "ModuleMath.h"
#include "ModuleSys.h"
#ifdef ROXAL_ENABLE_GRPC
#include "ModuleGrpc.h"
#endif
#ifdef ROXAL_ENABLE_DDS
#include "dds/ModuleDDS.h"
#endif
#ifdef ROXAL_ENABLE_REGEX
#include "RegexWrapper.h"
#endif
#include "ThreadManager.h"
#include "SimpleMarkSweepGC.h"
#include <Eigen/Dense>
#include <core/types.h>
#include <core/common.h>
#include <core/AST.h>
#include <fstream>
#include <cstdio>
#include <iostream>
#include <stdexcept>
#include <atomic>
#include <dlfcn.h>   // dlopen the qt module plugin on `import qt`
#ifdef __linux__
#include <pthread.h>
#include <sched.h>
#include <cstring>
#endif

using namespace roxal;

// Static thread_local definitions for native call timing instrumentation
thread_local TimePoint VM::nativeCallDeadline_ { TimePoint::max() };
thread_local ustring VM::nativeCallContext_;
thread_local std::string VM::nativeCallOverrun_;
thread_local bool VM::inDataflowBody_ { false };
thread_local OutputRoute VM::currentOutputRoute_ {};
thread_local std::string* VM::debugEvalCapture_ { nullptr };

VM::DebugEvaluationScope::DebugEvaluationScope(std::string* capture)
    : previous(debugEvalCapture_)
{
    debugEvalCapture_ = capture;
}

VM::DebugEvaluationScope::~DebugEvaluationScope()
{
    debugEvalCapture_ = previous;
}

std::string VM::consumeNativeCallOverrun()
{
    std::string result;
    result.swap(nativeCallOverrun_);
    return result;
}

#ifdef __linux__
namespace {
// The CPUs the process started with, captured during static initialization --
// on the main thread, before anything can have re-pinned it.
struct StartupCpus {
    cpu_set_t set;
    StartupCpus()
    {
        CPU_ZERO(&set);
        if (sched_getaffinity(0, sizeof(set), &set) != 0)
            CPU_ZERO(&set);
    }
};
const StartupCpus startupCpus;
}
#endif

bool VM::demoteCurrentThreadToNonRT()
{
#ifdef __linux__
    std::string failure;

    // Keep SCHED_RESET_ON_FORK as it is: clearing it needs CAP_SYS_NICE even
    // when lowering the policy, so asking for plain SCHED_OTHER fails with
    // EPERM -- leaving the thread RT -- for a host running on RLIMIT_RTPRIO.
    const int current = sched_getscheduler(0);
    const int resetOnFork = current == -1 ? 0 : (current & SCHED_RESET_ON_FORK);
    sched_param param {};
    param.sched_priority = 0;
    if (const int rc = pthread_setschedparam(pthread_self(), SCHED_OTHER | resetOnFork, &param); rc != 0)
        failure = std::string("SCHED_OTHER: ") + std::strerror(rc);

    const int rtCore = rtCoreExclusion();
    if (rtCore >= 0 && rtCore < CPU_SETSIZE) {
        cpu_set_t cpus = startupCpus.set;
        CPU_CLR(rtCore, &cpus);
        if (CPU_COUNT(&cpus) == 0) {
            // Started on the RT core alone: everything else that is online.
            const unsigned numCpus = std::thread::hardware_concurrency();
            for (unsigned i = 0; i < numCpus && i < CPU_SETSIZE; ++i)
                if (static_cast<int>(i) != rtCore)
                    CPU_SET(i, &cpus);
        }
        if (CPU_COUNT(&cpus) > 0) {
            if (const int rc = pthread_setaffinity_np(pthread_self(), sizeof(cpus), &cpus); rc != 0)
                failure += (failure.empty() ? "" : "; ") + std::string("CPU set: ") + std::strerror(rc);
        }
    }

    if (failure.empty())
        return true;
    // Once per process: every thread Roxal starts calls this, so a host set up
    // this way would otherwise get the same warning for each of them.
    static std::atomic<bool> reported { false };
    if (!reported.exchange(true))
        emitDiagnostic("could not make a worker thread non-RT (" + failure
                       + "); it keeps its creator's scheduling and CPUs",
                       OutputSeverity::Warning, "embed");
    return false;
#else
    return true;
#endif
}

namespace {
std::atomic<std::thread::id> vmMainThreadId{};
}

void VM::markMainThread()
{
    std::thread::id expected{};
    vmMainThreadId.compare_exchange_strong(expected, std::this_thread::get_id());
}

bool VM::onMainThread()
{
    return vmMainThreadId.load(std::memory_order_relaxed) == std::this_thread::get_id();
}

namespace {

// Staging slots for CLI-provided limits. These are written before the VM
// singleton exists and copied into the instance once it is constructed.
std::atomic<size_t> configuredStackLimit{VM::DefaultMaxStack};
std::atomic<size_t> configuredCallFrameLimit{VM::DefaultMaxCallFrames};
std::atomic<VM::CacheMode> configuredCacheMode{VM::CacheMode::Normal};
// True on the thread running the VM constructor, for as long as it runs.
thread_local bool constructingVMOnThisThread = false;
std::mutex configuredModulePathsMutex;
std::vector<std::string> configuredModulePaths;


Value resolveCanonicalRuntimeObjectType(const Value& typeVal);
bool isCompatibleRuntimeObjectArg(const Value& slot, const Value& expectedType);

void appendUnique(std::vector<std::string>& target, const std::vector<std::string>& additions)
{
    for (const auto& path : additions) {
        if (std::find(target.begin(), target.end(), path) == target.end())
            target.push_back(path);
    }
}

struct BoundCallGuard {
    explicit BoundCallGuard(Thread* thread) : thread_(thread) {}
    BoundCallGuard(const BoundCallGuard&) = delete;
    BoundCallGuard& operator=(const BoundCallGuard&) = delete;
    ~BoundCallGuard() {
        if (thread_) {
            thread_->currentBoundCall = Value::nilVal();
        }
    }

private:
    Thread* thread_;
};

std::filesystem::path resolveExecutablePath()
{
#if defined(_WIN32)
    std::wstring buffer(MAX_PATH, L'\0');
    for (;;) {
        DWORD len = GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
        if (len == 0)
            return {};
        if (len < buffer.size()) {
            buffer.resize(len);
            break;
        }
        buffer.resize(buffer.size() * 2);
    }
    std::error_code ec;
    auto canonical = std::filesystem::weakly_canonical(std::filesystem::path(buffer), ec);
    if (!ec)
        return canonical;
    return std::filesystem::path(buffer);
#else
    std::error_code ec;
    auto link = std::filesystem::read_symlink("/proc/self/exe", ec);
    if (ec)
        return {};
    std::error_code canonEc;
    auto canonical = std::filesystem::weakly_canonical(link, canonEc);
    if (!canonEc)
        return canonical;
    return link;
#endif
}

#ifdef ROXAL_ENABLE_QT
// Load the qt module from its dlopen'd plugin (libroxalqt.so). The roxal binary links no
// Qt; the plugin (built beside the executable) carries the qt module + its Qt6 deps and is
// opened only here, on the first `import qt`. Core symbols the plugin references resolve
// from this executable (linked with -rdynamic / ENABLE_EXPORTS). Throws a descriptive
// std::runtime_error if the plugin or its Qt runtime can't be loaded — the import path
// turns that into a clean compile error. The handle is intentionally never dlclose'd
// (Qt installs static state + atexit handlers that must outlive the process's teardown).
ptr<BuiltinModule> loadQtPluginModule()
{
    using CreateFn = BuiltinModule* (*)();
    static void* handle = nullptr;
    static CreateFn create = nullptr;

    if (!create) {
        std::vector<std::string> candidates;
        const auto exePath = resolveExecutablePath();
        if (!exePath.empty())
            candidates.push_back((exePath.parent_path() / "libroxalqt.so").string());
        for (const auto& p : VM::instance().getModulePaths())
            candidates.push_back((std::filesystem::path(p) / "libroxalqt.so").string());
        candidates.push_back("libroxalqt.so");  // loader search: rpath / LD_LIBRARY_PATH / ldconfig

        std::string lastErr = "not found";
        for (const auto& cand : candidates) {
            dlerror();  // clear any stale error
            handle = dlopen(cand.c_str(), RTLD_NOW | RTLD_LOCAL);
            if (handle) break;
            if (const char* e = dlerror()) lastErr = e;
        }
        if (!handle)
            throw std::runtime_error(
                "the 'qt' module requires the Qt plugin (libroxalqt.so) and the Qt6 runtime "
                "libraries, which could not be loaded: " + lastErr);

        create = reinterpret_cast<CreateFn>(dlsym(handle, "roxal_qt_create_module"));
        if (!create)
            throw std::runtime_error(
                "the 'qt' plugin (libroxalqt.so) is missing its roxal_qt_create_module entry point");
    }

    BuiltinModule* mod = create();
    if (!mod)
        throw std::runtime_error("the 'qt' plugin failed to create its module instance");
    return ptr<BuiltinModule>::from_raw(mod);
}
#endif // ROXAL_ENABLE_QT

} // namespace

std::filesystem::path VM::executablePath()
{
    return resolveExecutablePath();
}

std::vector<std::string> VM::defaultModuleSearchPaths()
{
    std::vector<std::string> defaults;
    const auto exePath = resolveExecutablePath();
    if (exePath.empty())
        return defaults;

    const auto exeDir = exePath.parent_path();

    auto addIfDir = [&](const std::filesystem::path& candidate) {
        if (candidate.empty())
            return;
        std::error_code ec;
        auto normalized = std::filesystem::weakly_canonical(candidate, ec);
        const auto& resolved = ec ? candidate : normalized;
        ec.clear();
        if (!std::filesystem::is_directory(resolved, ec) || ec)
            return;
        auto pathStr = resolved.string();
        if (std::find(defaults.begin(), defaults.end(), pathStr) == defaults.end())
            defaults.push_back(pathStr);
    };

    addIfDir(exeDir / ".." / "share" / "roxal");
    addIfDir(exeDir / ".." / "modules");
    addIfDir(exeDir / "modules");

    return defaults;
}

std::string VM::versionString()
{
    std::string version =
    #ifdef ROXAL_VERSION
        ROXAL_VERSION;
    #else
        "unknown";
    #endif

    if (version.empty())
        version = "unknown";

    const std::string prerelease =
#ifdef ROXAL_PRERELEASE
        ROXAL_PRERELEASE;
#else
        "";
#endif

    std::string gitHash =
#ifdef ROXAL_GIT_HASH
        ROXAL_GIT_HASH;
#else
        "unknown";
    #endif
    if (gitHash.empty())
        gitHash = "unknown";

    std::string fullVersion = version;
    if (!prerelease.empty())
        fullVersion += "-" + prerelease;
    fullVersion += "+" + gitHash;

    return fullVersion;
}

std::vector<std::string> VM::featureStrings()
{
    std::vector<std::string> features;
#ifdef ROXAL_UNICODE_BACKEND_ICU
    features.push_back("icu");
#endif
#ifdef ROXAL_ENABLE_FILEIO
    features.push_back("fileio");
#endif
#ifdef ROXAL_ENABLE_GRPC
    features.push_back("grpc");
#endif
#ifdef ROXAL_ENABLE_DDS
    features.push_back("dds");
#endif
#ifdef ROXAL_ENABLE_REGEX
    features.push_back("regex");
#endif
#ifdef ROXAL_ENABLE_XML
    features.push_back("xml");
#endif
#ifdef ROXAL_ENABLE_SOCKET
    features.push_back("socket");
#endif
#ifdef ROXAL_ENABLE_FFI
    features.push_back("ffi");
#endif
#ifdef ROXAL_COMPUTE_SERVER
    features.push_back("server");
#endif
#ifdef ROXAL_ENABLE_AI_NN
    features.push_back("nn");
#endif
#ifdef ROXAL_ENABLE_TRITON
    features.push_back("triton");
#endif
#ifdef ROXAL_ENABLE_MEDIA
    features.push_back("media");
#endif
#ifdef ROXAL_ENABLE_QT
    features.push_back("qt");
#endif
#ifdef ROXAL_ENABLE_INSPECT
    features.push_back("inspect");
#endif
#ifdef ROXAL_ENABLE_WEB
    features.push_back("web");
#endif
    return features;
}

std::string VM::featureString()
{
    const auto features = featureStrings();
    if (features.empty())
        return {};

    std::ostringstream out;
    out << "[";
    for (size_t i = 0; i < features.size(); ++i) {
        if (i > 0)
            out << ",";
        out << features[i];
    }
    out << "]";
    return out.str();
}

VM::ScopedOutputRoute::ScopedOutputRoute(const OutputRoute& route)
    : previous(currentOutputRoute_)
{
    currentOutputRoute_ = route;
}

VM::ScopedOutputRoute::~ScopedOutputRoute()
{
    currentOutputRoute_ = previous;
}

const OutputRoute& VM::currentOutputRoute()
{
    return currentOutputRoute_;
}

void VM::emitOutput(const OutputEventView& event, OutputDelivery delivery)
{
    // A debugger evaluation's prints and errors belong to its result, not
    // the program's output.
    if (debugEvalCapture_) {
        debugEvalCapture_->append(event.text);
        if (event.kind != OutputKind::Print && !event.text.empty() && event.text.back() != '\n')
            debugEvalCapture_->push_back('\n');
        return;
    }
#ifdef ROXAL_COMPUTE_SERVER
    if (currentOutputRoute_.routesRemotely()) {
        auto conn = currentOutputRoute_.remoteConn.lock();
        if (delivery == OutputDelivery::LocalAndCallRoute) {
            // Chunks shipped to a compute server retain the client's source
            // name, but the .rox file itself is not shipped.  Give the server
            // operator the diagnostic text while leaving source resolution to
            // the originating client's sink.
            OutputEventView localEvent = event;
            localEvent.presentation = withoutPresentation(
                localEvent.presentation, OutputPresentation::SourceExcerpt);
            OutputRouter::emit(localEvent);
            if (conn)
                conn->sendOutputEvent(currentOutputRoute_.remoteCallId, event);
            return;
        }
        if (delivery == OutputDelivery::FollowCallRoute && conn) {
            conn->sendOutputEvent(currentOutputRoute_.remoteCallId, event);
            return;
        }
    }
#endif
    OutputRouter::emit(event);
}

void VM::emitDiagnostic(std::string_view text,
                        OutputSeverity severity,
                        std::string_view category,
                        bool flush)
{
    // Diagnostics and logs are records, not pre-terminated stream fragments.
    // print() remains verbatim because its `end` argument is content.
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r'))
        text.remove_suffix(1);

    OutputEventView event;
    event.kind = OutputKind::Diagnostic;
    event.severity = severity;
    event.channel = "stderr";
    event.category = category;
    event.text = text;
    event.flush = flush;
    emitOutput(event, OutputDelivery::LocalAndCallRoute);
}

// Map BuiltinType to ValueType for automatic type conversion at call sites.
// Returns nullopt for types that don't support automatic conversion (e.g.
// Object, Actor — these are user-defined types where toType() doesn't apply).
static std::optional<ValueType> builtinToValueType(type::BuiltinType bt)
{
    switch (bt) {
        case type::BuiltinType::Nil:     return ValueType::Nil;
        case type::BuiltinType::Bool:    return ValueType::Bool;
        case type::BuiltinType::Byte:    return ValueType::Byte;
        case type::BuiltinType::Int:     return ValueType::Int;
        case type::BuiltinType::Real:    return ValueType::Real;
        case type::BuiltinType::Decimal: return ValueType::Decimal;
        case type::BuiltinType::String:  return ValueType::String;
        case type::BuiltinType::Range:   return ValueType::Range;
        case type::BuiltinType::List:    return ValueType::List;
        case type::BuiltinType::Dict:    return ValueType::Dict;
        case type::BuiltinType::Vector:  return ValueType::Vector;
        case type::BuiltinType::Matrix:  return ValueType::Matrix;
        case type::BuiltinType::Tensor:  return ValueType::Tensor;
        case type::BuiltinType::Orient:  return ValueType::Orient;
        case type::BuiltinType::Event:   return ValueType::Event;
        case type::BuiltinType::Signal:  return ValueType::Signal;
        case type::BuiltinType::Enum:    return ValueType::Enum;
        default:
            return std::nullopt; // Object, Actor, Func, Type — no auto-conversion
    }
}

static ptr<type::Type> builtinConstructorType(ValueType t)
{
    using PT = type::Type::FuncType::ParamType;
    switch (t) {
        case ValueType::Signal: {
            static ptr<type::Type> sigType;
            if (!sigType) {
                sigType = make_ptr<type::Type>(type::BuiltinType::Func);
                sigType->func = type::Type::FuncType();
                PT pFreq(toUnicodeString("freq"));
                pFreq.type = make_ptr<type::Type>(type::BuiltinType::Real);
                pFreq.hasDefault = false;
                PT pInit(toUnicodeString("initial"));
                pInit.hasDefault = true;
                sigType->func->params = {pFreq, pInit};
            }
            return sigType;
        }
        case ValueType::Tensor: {
            static ptr<type::Type> tensorType;
            if (!tensorType) {
                tensorType = make_ptr<type::Type>(type::BuiltinType::Func);
                tensorType->func = type::Type::FuncType();
                PT pShape(toUnicodeString("shape"));
                pShape.type = make_ptr<type::Type>(type::BuiltinType::List);
                pShape.hasDefault = false;
                PT pData(toUnicodeString("data"));
                pData.type = make_ptr<type::Type>(type::BuiltinType::List);
                pData.hasDefault = true;
                PT pDtype(toUnicodeString("dtype"));
                pDtype.type = make_ptr<type::Type>(type::BuiltinType::String);
                pDtype.hasDefault = true;
                PT pBytes(toUnicodeString("bytes"));
                pBytes.type = make_ptr<type::Type>(type::BuiltinType::List);
                pBytes.hasDefault = true;
                // Appended last so existing positional (shape, data, dtype) calls are unaffected.
                tensorType->func->params = {pShape, pData, pDtype, pBytes};
            }
            return tensorType;
        }
        case ValueType::Orient: {
            static ptr<type::Type> orientType;
            if (!orientType) {
                orientType = make_ptr<type::Type>(type::BuiltinType::Func);
                orientType->func = type::Type::FuncType();
                PT pRpy(toUnicodeString("rpy"));    pRpy.hasDefault = true;
                PT pR(toUnicodeString("r"));        pR.hasDefault = true;
                PT pP(toUnicodeString("p"));        pP.hasDefault = true;
                PT pY(toUnicodeString("y"));        pY.hasDefault = true;
                PT pEuler(toUnicodeString("euler")); pEuler.hasDefault = true;
                PT pAxes(toUnicodeString("axes"));  pAxes.hasDefault = true;
                PT pQuat(toUnicodeString("quat"));  pQuat.hasDefault = true;
                PT pMat(toUnicodeString("mat"));    pMat.hasDefault = true;
                PT pAxis(toUnicodeString("axis"));  pAxis.hasDefault = true;
                PT pAngle(toUnicodeString("angle")); pAngle.hasDefault = true;
                orientType->func->params = {pRpy, pR, pP, pY, pEuler, pAxes, pQuat, pMat, pAxis, pAngle};
            }
            return orientType;
        }
        default:
            return nullptr;
    }
}


// Orient constructor helpers

static std::array<int,3> parseEulerAxes(const std::string& axes)
{
    if (axes.size() != 3)
        throw std::runtime_error("orient euler axes must be 3 characters (e.g., 'ZXZ', 'XYZ'), got '" + axes + "'");
    std::array<int,3> result;
    for (int i = 0; i < 3; ++i) {
        switch (axes[i]) {
            case 'X': case 'x': result[i] = 0; break;
            case 'Y': case 'y': result[i] = 1; break;
            case 'Z': case 'z': result[i] = 2; break;
            default: throw std::runtime_error("orient euler axes must be X, Y, or Z, got '" + std::string(1, axes[i]) + "'");
        }
    }
    return result;
}

static Eigen::Vector3d axisVector(int axisIndex)
{
    switch (axisIndex) {
        case 0: return Eigen::Vector3d::UnitX();
        case 1: return Eigen::Vector3d::UnitY();
        case 2: return Eigen::Vector3d::UnitZ();
        default: throw std::runtime_error("invalid axis index");
    }
}

// Extract angle in radians from a Value that is either a sys.quantity with angle dimension
// or a bare zero. Non-zero bare reals are rejected.
static double extractAngleRadians(const Value& v)
{
    if (v.isNumber()) {
        double val = v.isReal() ? v.asReal() : static_cast<double>(v.asInt());
        if (val == 0.0) return 0.0;
        throw std::runtime_error("orient angle arguments must be quantity (e.g. 45deg or 0.785rad), not bare numbers");
    }
    if (!isObjectInstance(v))
        throw std::runtime_error("orient angle arguments must be quantity (e.g. 45deg or 0.785rad)");

    ObjectInstance* inst = asObjectInstance(v);
    Value dVal = inst->getProperty("_d");
    if (!isList(dVal) || asList(dVal)->length() != 4)
        throw std::runtime_error("orient angle argument is not a valid quantity");

    ObjList* dList = asList(dVal);
    // Verify angle dimension [0,0,0,1]
    if (dList->getElement(0).asInt() != 0 || dList->getElement(1).asInt() != 0 ||
        dList->getElement(2).asInt() != 0 || dList->getElement(3).asInt() != 1)
        throw std::runtime_error("orient angle argument must have angle dimension (e.g. deg or rad)");

    Value vVal = inst->getProperty("_v");
    return vVal.isReal() ? vVal.asReal() : static_cast<double>(vVal.asInt());
}

// Extract 3 angle radians from a vector (already quantity-extracted to SI) or a list of 3 quantities
static Eigen::Vector3d extractAngleVector3(const Value& v)
{
    if (isVector(v)) {
        auto* vec = asVector(v);
        if (vec->length() != 3)
            throw std::runtime_error("orient angle vector must have 3 elements");
        return Eigen::Vector3d(vec->vec()[0], vec->vec()[1], vec->vec()[2]);
    }
    if (isList(v)) {
        auto* lst = asList(v);
        if (lst->length() != 3)
            throw std::runtime_error("orient angle list must have 3 elements");
        return Eigen::Vector3d(
            extractAngleRadians(lst->getElement(0)),
            extractAngleRadians(lst->getElement(1)),
            extractAngleRadians(lst->getElement(2)));
    }
    throw std::runtime_error("orient expects a vector or list of 3 angles");
}


static bool isExceptionType(ObjObjectType* type)
{
    while (type) {
        if (toUTF8StdString(type->name) == "exception")
            return true;
        if (type->superType.isNil())
            break;
        type = asObjectType(type->superType);
    }
    return false;
}


void VM::configureStackLimits(size_t stackSize, size_t callFrameLimit)
{
    if (stackSize == 0 || callFrameLimit == 0)
        throw std::invalid_argument("Stack size and call frame limit must be greater than zero.");

    configuredStackLimit.store(stackSize, std::memory_order_relaxed);
    configuredCallFrameLimit.store(callFrameLimit, std::memory_order_relaxed);

    if (vmConstructed_.load(std::memory_order_acquire)) {
        VM::instance().setStackLimits(stackSize, callFrameLimit);
    }
}


void VM::configureCacheMode(CacheMode mode)
{
    configuredCacheMode.store(mode, std::memory_order_relaxed);

    if (vmConstructed_.load(std::memory_order_acquire)) {
        VM::instance().setCacheMode(mode);
    }
}

void VM::configureModulePaths(const std::vector<std::string>& modulePaths)
{
    std::lock_guard<std::mutex> lock(configuredModulePathsMutex);
    appendUnique(configuredModulePaths, modulePaths);

    if (vmConstructed_.load(std::memory_order_acquire)) {
        VM::instance().appendModulePaths(modulePaths);
    }
}


void VM::setStackLimits(size_t stackSize, size_t callFrameLimitValue)
{
    if (stackSize == 0 || callFrameLimitValue == 0)
        throw std::invalid_argument("Stack size and call frame limit must be greater than zero.");

    stackLimit = stackSize;
    callFrameLimit = callFrameLimitValue;
}


// Identifies which param indices require closure default evaluation.
// Returns vector of param indices that need closure evaluation (empty if none).
std::vector<size_t> VM::getClosureDefaultParamIndices(
    ptr<type::Type> funcType,
    const std::vector<Value>& defaults,
    const CallSpec& callSpec,
    const std::map<int32_t, Value>& paramDefaultFuncs)
{
    std::vector<size_t> indices;
    const auto& params = funcType->func.value().params;
    auto paramPositions = callSpec.paramPositions(funcType, true);

    for (size_t pi = 0; pi < params.size(); ++pi) {
        int pos = paramPositions[pi];
        // If arg is supplied explicitly (pos >= 0) or has static default (pi < defaults.size()),
        // no closure evaluation needed
        if (pos >= 0 || pi < defaults.size())
            continue;
        // Check if this param has a closure default
        auto it = paramDefaultFuncs.find(params[pi]->nameHashCode);
        if (it != paramDefaultFuncs.end())
            indices.push_back(pi);
    }
    return indices;
}

// Marshal args without evaluating closure defaults.
// For params that need closure evaluation, stores nilVal() placeholder.
size_t VM::marshalArgsPartial(ptr<type::Type> funcType,
                              const std::vector<Value>& defaults,
                              const CallSpec& callSpec,
                              Value* out,
                              bool includeReceiver,
                              const Value& receiver,
                              const std::map<int32_t, Value>& paramDefaultFuncs)
{
    const auto& params = funcType->func.value().params;
    auto paramPositions = callSpec.paramPositions(funcType, true);

    size_t idx = 0;
    if (includeReceiver)
        out[idx++] = receiver;

    for (size_t pi = 0; pi < params.size(); ++pi) {
        Value arg;
        bool needsClosureDefault = false;
        int pos = paramPositions[pi];
        if (pos >= 0)
            arg = *(&(*thread->stackTop) - callSpec.argCount + pos);
        else if (pi < defaults.size())
            arg = defaults[pi];
        else {
            // Check if this param has a closure default
            auto it = paramDefaultFuncs.find(params[pi]->nameHashCode);
            if (it != paramDefaultFuncs.end()) {
                // Closure default - store placeholder (will be filled by continuation)
                arg = Value::nilVal();
                needsClosureDefault = true;
            } else {
                arg = Value::nilVal();
            }
        }

        // Skip type conversion for params that will be filled by closure evaluation
        if (!needsClosureDefault && params[pi].has_value() && params[pi]->type.has_value()) {
            auto vt = builtinToValueType(params[pi]->type.value()->builtin);
            if (vt.has_value()) {
                bool strictConv = false;
                if (thread->frames.size() >= 1)
                    strictConv = (thread->frames.end()-1)->strict;
                arg = toType(vt.value(), arg, strictConv);
            }
        }
        out[idx++] = arg;
    }
    return idx;
}

size_t VM::marshalArgs(ptr<type::Type> funcType,
                       const std::vector<Value>& defaults,
                       const CallSpec& callSpec,
                       Value* out,
                       bool includeReceiver,
                       const Value& receiver,
                       const std::map<int32_t, Value>& paramDefaultFuncs)
{
    const auto& params = funcType->func.value().params;
    auto paramPositions = callSpec.paramPositions(funcType, true);

    size_t idx = 0;
    if (includeReceiver)
        out[idx++] = receiver;

    for(size_t pi = 0; pi < params.size(); ++pi) {
        Value arg;
        int pos = paramPositions[pi];
        if (pos >= 0)
            arg = *(&(*thread->stackTop) - callSpec.argCount + pos);
        else if (pi < defaults.size())
            arg = defaults[pi];
        else {
            // Closure defaults are handled via continuation mechanism in callNativeFn()
            // before marshalArgs() is called. If we reach here with a closure default,
            // something is wrong.
            auto it = paramDefaultFuncs.find(params[pi]->nameHashCode);
            assert(it == paramDefaultFuncs.end() &&
                   "Closure default params should be handled via continuation, not marshalArgs");
            arg = Value::nilVal();
        }

        if (params[pi].has_value() && params[pi]->type.has_value()) {
            // Skip conversion for futures whose promised type matches the param type
            auto vt = builtinToValueType(params[pi]->type.value()->builtin);
            if (isFuture(arg) && vt.has_value() && isFutureAssignableTo(arg, vt.value())) {
                // pass future through as-is
            } else if (vt.has_value()) {
                bool strictConv = false;
                if (thread->frames.size() >= 1)
                    strictConv = (thread->frames.end()-1)->strict;
                arg = toType(vt.value(), arg, strictConv);
            }
        }
        out[idx++] = arg;
    }
    return idx;
}

bool VM::callNativeFn(NativeFn fn, ptr<type::Type> funcType,
                      const std::vector<Value>& defaults,
                      const CallSpec& callSpec,
                      bool includeReceiver,
                      const Value& receiver,
                      const Value& declFunction,
                      uint32_t resolveArgMask)
{
#ifdef __EMSCRIPTEN__
    // Wasm cannot conservatively scan native frames: locals live in wasm
    // SSA registers outside linear memory, so a Value whose only reference
    // is a builtin's C++ local is invisible to the collector. Make every
    // native call a no-park section instead -- collections wait until this
    // thread is back at an interpreter boundary, where all live Values sit
    // in traced storage. (Native builds keep the conservative scan, which
    // covers these frames via the register spill at park.)
    SimpleMarkSweepGC::GCNoParkScope nativeCover;
#endif
    Thread* currentThread = thread.get();
    if (currentThread)
        currentThread->lastNativeCallRaised = false;
    auto stackDepthBefore = thread ? static_cast<size_t>(thread->stackTop - thread->stack.begin()) : 0;
    auto frameDepthBefore = thread ? thread->frames.size() : 0;
    struct NativeCallGuard {
        Thread* t;
        explicit NativeCallGuard(Thread* thread) : t(thread) {
            if (t)
                t->nativeCallDepth++;
        }
        ~NativeCallGuard() {
            if (t)
                t->nativeCallDepth--;
        }
    } nativeCallGuard(currentThread);

    try {
        if (funcType) {
            size_t paramCount = funcType->func.value().params.size() + (includeReceiver ? 1 : 0);
            static const std::map<int32_t, Value> emptyDefaults;
            const auto& paramDefaults = declFunction.isNonNil() ? asFunction(declFunction)->paramDefaultFunc : emptyDefaults;

            // Check if any params need closure default evaluation
            auto closureIndices = getClosureDefaultParamIndices(funcType, defaults, callSpec, paramDefaults);

            if (!closureIndices.empty()) {
                // Defer native call: set up state and push first closure default frame
                auto& state = thread->pushNativeDefaultParam();
                state.nativeFunc = fn;
                state.funcType = funcType;
                state.staticDefaults = defaults;
                state.callSpec = callSpec;
                state.includeReceiver = includeReceiver;
                state.receiver = receiver;
                state.declFunction = declFunction;
                state.resolveArgMask = resolveArgMask;
                state.closureParamIndices = std::move(closureIndices);
                state.nextClosureIndex = 0;
                state.paramDefaultFuncs = paramDefaults;
                state.originalArgCount = callSpec.argCount;

                // Partially marshal args (without evaluating closure defaults)
                state.argsBuffer.resize(paramCount);
                marshalArgsPartial(funcType, defaults, callSpec, state.argsBuffer.data(),
                                   includeReceiver, receiver, paramDefaults);

                // Push first closure default frame
                size_t paramIdx = state.closureParamIndices[0];
                const auto& params = funcType->func.value().params;
                auto it = paramDefaults.find(params[paramIdx]->nameHashCode);
                Value defFunc = it->second;
                Value defClosure = Value::closureVal(defFunc);

                // Check for captured variables (not allowed in default params)
                if (asClosure(defClosure)->upvalues.size() > 0) {
                    thread->popNativeDefaultParam();
                    auto paramName = params[paramIdx]->name;
                    runtimeError("Captured variables in default parameter '" + toUTF8StdString(paramName) +
                                "' value expressions are not allowed.");
                    return false;
                }

                // Set up continuation callback that will process each default value
                auto& cont = thread->pushContinuation();
                cont.state = Value::nilVal();  // State is in nativeDefaultParamState
                cont.resultSlotIndex = -1;     // We handle stack cleanup ourselves
                cont.onComplete = [](VM& vm, Value defaultValue) -> bool {
                    return vm.processNativeDefaultParamDispatch(defaultValue);
                };

                // Push closure and call it using continuation mechanism
                push(defClosure);
                if (!call(asClosure(defClosure), CallSpec(0))) {
                    thread->popNativeDefaultParam();
                    thread->popContinuation();
                    return false;
                }
                thread->frames.back().isContinuationCallback = true;
                if (thread->hasContinuation())
                    thread->currentContinuation().callbackFrameDepth = thread->frames.size();
                return true;  // Deferred - execute() will continue with closure frame
            }

            // Check if any params need async user-defined conversion (operator->T or constructor)
            {
                const auto& params = funcType->func.value().params;
                auto paramPositions = callSpec.paramPositions(funcType, true);
                std::vector<size_t> asyncConvIndices;
                for (size_t pi = 0; pi < params.size(); ++pi) {
                    if (!params[pi].has_value() || !params[pi]->type.has_value())
                        continue;
                    int pos = paramPositions[pi];
                    if (pos < 0) continue; // default or missing — sync path handles it
                    Value arg = *(&(*thread->stackTop) - callSpec.argCount + pos);
                    bool nativeStrictCtx = !thread->frames.empty() && (thread->frames.end()-1)->strict;
                    if (needsAsyncConversion(arg, params[pi]->type.value(), nativeStrictCtx))
                        asyncConvIndices.push_back(pi);
                }

                if (!asyncConvIndices.empty()) {
                    // Defer: marshal args without converting async params, then push conversion frames
                    auto& state = thread->pushNativeParamConversion();
                    state.nativeFunc = fn;
                    state.funcType = funcType;
                    state.callSpec = callSpec;
                    state.includeReceiver = includeReceiver;
                    state.receiver = receiver;
                    state.declFunction = declFunction;
                    state.resolveArgMask = resolveArgMask;
                    state.originalArgCount = callSpec.argCount;

                    // Marshal args — sync conversions happen here; async params get default
                    // toType result (e.g. "<object Foo>" for string) which we'll overwrite
                    state.argsBuffer.resize(paramCount);
                    // For async params, store original value (skip toType which may throw)
                    // Use marshalArgsPartial which handles defaults but still does toType;
                    // override async param slots with original values afterward
                    marshalArgsPartial(funcType, defaults, callSpec, state.argsBuffer.data(),
                                       includeReceiver, receiver, paramDefaults);
                    // Overwrite async param slots with original (unconverted) values
                    for (size_t pi : asyncConvIndices) {
                        int pos = paramPositions[pi];
                        if (pos >= 0) {
                            Value arg = *(&(*thread->stackTop) - callSpec.argCount + pos);
                            state.argsBuffer[pi + (includeReceiver ? 1 : 0)] = arg;
                        }
                    }

                    state.conversionParamIndices = std::move(asyncConvIndices);
                    state.nextConversionIndex = 0;

                    // Set up continuation
                    auto& cont = thread->pushContinuation();
                    cont.state = Value::nilVal();
                    cont.resultSlotIndex = -1;
                    cont.onComplete = [](VM& vm, Value convertedValue) -> bool {
                        return vm.processNativeParamConversion(convertedValue);
                    };

                    // Push first conversion frame
                    size_t firstParamIdx = state.conversionParamIndices[0];
                    size_t firstBufIdx = firstParamIdx + (includeReceiver ? 1 : 0);
                    const auto& firstParamType = params[firstParamIdx]->type.value();
                    bool nativeStrictCtx2 = !thread->frames.empty() && (thread->frames.end()-1)->strict;
                    if (!pushParamConversionFrame(state.argsBuffer[firstBufIdx], firstParamType, nativeStrictCtx2)) {
                        thread->popNativeParamConversion();
                        thread->popContinuation();
                        runtimeError("Failed to set up parameter conversion");
                        return false;
                    }
                    return true;  // Deferred — execute() continues with conversion frame
                }
            }

            // No async conversions needed - proceed with immediate call (original code path)
            constexpr size_t Small = 8;
            Value stackArgs[Small];
            std::vector<Value> heapArgs;
            Value* buf = stackArgs;
            if (paramCount > Small) {
                heapArgs.resize(paramCount);
                buf = heapArgs.data();
            }
            size_t actual = marshalArgs(funcType, defaults, callSpec, buf, includeReceiver, receiver, paramDefaults);

            // Non-blocking resolution of future args indicated by mask
            if (resolveArgMask) {
                for (size_t i = 0; i < actual && resolveArgMask >> i; ++i) {
                    if ((resolveArgMask & (1u << i)) && isFuture(buf[i])) {
                        auto s = buf[i].tryResolveFuture();
                        if (s == FutureStatus::Pending) {
                            thread->awaitedFuture = buf[i];
                            return true;
                        }
                        if (s == FutureStatus::Error) return false;
                    }
                }
            }

            ArgsView view{buf, actual};
            Value result;
            if (nativeCallTimingEnabled_ && nativeCallDeadline_ != TimePoint::max()) {
                auto before = TimePoint::currentTime();
                result = fn(*this, view);
                auto elapsed = TimePoint::currentTime() - before;
                auto remaining = nativeCallDeadline_ - before;
                if (elapsed > remaining) {
                    auto name = toUTF8StdString(nativeCallContext_);
                    nativeCallOverrun_ = "'" + name + "' took "
                        + std::to_string((long)elapsed.microSecs()) + "us (budget "
                        + std::to_string((long)remaining.microSecs()) + "us)";
                }
            } else {
                result = fn(*this, view);
            }
            bool unwound = false;
            if (thread) {
                auto stackDepthAfter = static_cast<size_t>(thread->stackTop - thread->stack.begin());
                auto frameDepthAfter = thread->frames.size();
                unwound = stackDepthAfter < stackDepthBefore || frameDepthAfter < frameDepthBefore;
            }
            // Skip stack cleanup only when THIS native call pushed frames (set up a
            // continuation or deferred call). Frame depth increase distinguishes this from
            // nested native calls during an outer continuation (e.g., len() inside
            // operator->string called via print()'s continuation — len should clean up normally).
            bool thisCallPushedFrames = thread && thread->frames.size() > frameDepthBefore;
            if (currentThread && (currentThread->exceptionJumpPending.load(std::memory_order_relaxed) || unwound)) {
                currentThread->exceptionJumpPending.store(false, std::memory_order_relaxed);
                return true;
            }
            if (thisCallPushedFrames) {
                // Native set up a continuation — ensure resultSlot/stackBase are set
                // so processContinuationDispatch (or unwindFrame on exception) can
                // clean up the original callee+args area.
                if (thread->hasContinuation() && thread->currentContinuation().resultSlotIndex < 0) {
                    auto& cont = thread->currentContinuation();
                    ptrdiff_t calleePos = static_cast<ptrdiff_t>(stackDepthBefore - callSpec.argCount - 1);
                    cont.resultSlotIndex = calleePos;
                    cont.stackBaseIndex = calleePos + 1;
                }
                return true;
            }
            auto& waitSusp = thread->waitSuspension;
            if (waitSusp.active() && !waitSusp.resultSlot) {
                size_t calleePos = stackDepthBefore - callSpec.argCount - 1;
                waitSusp.resultSlot = &*(thread->stack.begin() + calleePos);
                waitSusp.frameDepth = thread->frames.size();
                return true;
            }
            // If resolveReturn is set and result is a future, trigger non-blocking
            // resolution — the dispatch loop will await and replace the result.
            if (isFuture(result) && declFunction.isNonNil() && isFunction(declFunction)) {
                auto* funcObj = asFunction(declFunction);
                if (funcObj->builtinInfo && funcObj->builtinInfo->resolveReturn) {
                    thread->awaitedFuture = result;
                    // Store the future as the result — it will be resolved in-place
                    // by the dispatch loop's awaitedFuture handler before the next
                    // instruction reads it.
                }
            }
            *(thread->stackTop - callSpec.argCount - 1) = result;
            popN(callSpec.argCount);
            return true;
        } else {
            Value* base = &(*thread->stackTop) - callSpec.argCount - (includeReceiver ? 1 : 0);
            size_t actual = static_cast<size_t>(callSpec.argCount + (includeReceiver ? 1 : 0));

            // Non-blocking resolution of future args indicated by mask
            if (resolveArgMask) {
                for (size_t i = 0; i < actual && resolveArgMask >> i; ++i) {
                    if ((resolveArgMask & (1u << i)) && isFuture(base[i])) {
                        auto s = base[i].tryResolveFuture();
                        if (s == FutureStatus::Pending) {
                            thread->awaitedFuture = base[i];
                            return true;
                        }
                        if (s == FutureStatus::Error) return false;
                    }
                }
            }

            ArgsView view{base, actual};
            Value result;
            if (nativeCallTimingEnabled_ && nativeCallDeadline_ != TimePoint::max()) {
                auto before = TimePoint::currentTime();
                result = fn(*this, view);
                auto elapsed = TimePoint::currentTime() - before;
                auto remaining = nativeCallDeadline_ - before;
                if (elapsed > remaining) {
                    auto name = toUTF8StdString(nativeCallContext_);
                    nativeCallOverrun_ = "'" + name + "' took "
                        + std::to_string((long)elapsed.microSecs()) + "us (budget "
                        + std::to_string((long)remaining.microSecs()) + "us)";
                }
            } else {
                result = fn(*this, view);
            }
            bool unwound = false;
            if (thread) {
                auto stackDepthAfter = static_cast<size_t>(thread->stackTop - thread->stack.begin());
                auto frameDepthAfter = thread->frames.size();
                unwound = stackDepthAfter < stackDepthBefore || frameDepthAfter < frameDepthBefore;
            }
            bool thisCallPushedFrames2 = thread && thread->frames.size() > frameDepthBefore;
            if (currentThread && (currentThread->exceptionJumpPending.load(std::memory_order_relaxed) || unwound)) {
                currentThread->exceptionJumpPending.store(false, std::memory_order_relaxed);
                return true;
            }
            if (thisCallPushedFrames2) {
                if (thread->hasContinuation() && thread->currentContinuation().resultSlotIndex < 0) {
                    auto& cont = thread->currentContinuation();
                    ptrdiff_t calleePos = static_cast<ptrdiff_t>(stackDepthBefore - callSpec.argCount - 1);
                    cont.resultSlotIndex = calleePos;
                    cont.stackBaseIndex = calleePos + 1;
                }
                return true;
            }
            auto& waitSusp = thread->waitSuspension;
            if (waitSusp.active() && !waitSusp.resultSlot) {
                size_t calleePos = stackDepthBefore - callSpec.argCount - 1;
                waitSusp.resultSlot = &*(thread->stack.begin() + calleePos);
                waitSusp.frameDepth = thread->frames.size();
                return true;
            }
            *(thread->stackTop - callSpec.argCount - 1) = result;
            popN(callSpec.argCount);
            return true;
        }
    } catch (std::exception& e) {
        // Convert the C++ exception into a Roxal exception so user code can
        // catch it via try/except. raiseException() jumps to the nearest
        // handler frame; if no handler exists on the call stack, it falls
        // through to runtimeError with an "Uncaught exception" message
        // (instead of letting the C++ exception escape and abort the VM).
        Value exc = Value::exceptionVal(Value::stringVal(toUnicodeString(e.what())));
        raiseException(exc);
        if (currentThread) {
            // Mirror the success-path flag clearing so the next native call's
            // pending-check doesn't see a stale flag.
            currentThread->exceptionJumpPending.store(false, std::memory_order_relaxed);
            // Signal to callers that an exception was raised, so they skip
            // success-path post-processing (e.g. construction overwriting the
            // result slot with the new instance).
            currentThread->lastNativeCallRaised = true;
        }
        return true;
    }
}

void roxal::scheduleEventHandlers(Value eventWeak, ObjEventType* ev, Value eventInstance, TimePoint when)
{
    Thread::PendingEvent baseEvent;
    baseEvent.when = when;
    baseEvent.eventType = eventWeak;
    baseEvent.instance = eventInstance;

    // Track which threads have already been scheduled for this event.
    // processPendingEvents() calls ALL handlers for an event type when processing
    // a single pending event, so we only need to schedule once per thread.
    std::unordered_set<Thread*> scheduledThreads;

    // Scan a snapshot: handler threads subscribe and unsubscribe while this
    // (any) thread emits.  Entries found dead are pruned after the scan.
    bool sawDead = false;
    for (const Value& sub : ev->subscribers.get()) {
        // Take a STRONG ref before touching the closure. The weak entry can
        // reach refcount zero concurrently (handler thread teardown), and the
        // retire path frees without consulting stacks -- so even reading
        // closure->handlerThread through a dying object does an atomic RMW
        // through its destructed weak_ptr's control block: heap corruption,
        // not just a stale read. isAlive() alone is the TOCTOU strongRef()'s
        // CAS closes; the strong ref then pins the closure for this body.
        Value handlerVal = sub.strongRef();
        if (handlerVal.isNil()) {
            sawDead = true;
            continue;
        }
        auto closure = asClosure(handlerVal);
        auto handlerThread = closure->handlerThread.lock();

        if (!handlerThread) {
            sawDead = true;
            continue;
        }

        // Skip if we've already scheduled an event to this thread
        if (scheduledThreads.count(handlerThread.get()) > 0)
            continue;

        Value key = eventWeak;
        auto regIt = handlerThread->eventHandlers.find(key);
        if (regIt == handlerThread->eventHandlers.end())
            continue;

        // Check if any handler on this thread should receive the event
        // (considering matchValue and targetFilter filters)
        bool shouldSchedule = false;
        for (const auto& reg : regIt->second) {
            if (!reg.closure.isAlive())
                continue;
            if (reg.matchValue.has_value()) {
                if (!isEventInstance(eventInstance))
                    continue;
                auto* inst = asEventInstance(eventInstance);
                // Look up the "value" property for signal change events
                static const int32_t valueHash = toUnicodeString("value").hashCode();
                auto it = inst->payload.find(valueHash);
                if (it == inst->payload.end())
                    continue;
                const Value& sample = it->second;
                if (!sample.equals(reg.matchValue.value(), /*strict=*/false))
                    continue;
            }
            // Check target filter (for 'where evt.target == <value>')
            if (reg.targetFilter.has_value()) {
                if (!isEventInstance(eventInstance))
                    continue;
                auto* inst = asEventInstance(eventInstance);
                // Look up the "target" property
                static const int32_t targetHash = toUnicodeString("target").hashCode();
                auto it = inst->payload.find(targetHash);
                if (it == inst->payload.end())
                    continue;
                const Value& eventTarget = it->second;
                if (!eventTarget.equals(reg.targetFilter.value(), /*strict=*/false))
                    continue;
            }
            shouldSchedule = true;
            break;
        }

        if (shouldSchedule) {
            scheduledThreads.insert(handlerThread.get());
            Thread::PendingEvent pending = baseEvent;
            pending.sequence = handlerThread->nextPendingEventId.fetch_add(1, std::memory_order_relaxed);
            handlerThread->pendingEvents.push(pending);
            handlerThread->pendingEventCount.fetch_add(1, std::memory_order_release);
            handlerThread->wake();
        }
    }

    if (sawDead) {
        ev->subscribers.erase_if([](const Value& sub) {
            Value strong = sub.strongRef();
            return strong.isNil() || asClosure(strong)->handlerThread.expired();
        });
    }
}




VM::VM()
    : cacheModeSetting(CacheMode::Normal)
{
    // See instance(): a setup step that reaches back for the singleton
    // must fail loudly rather than wait on its initialization guard.
    struct ConstructingMark {
        ConstructingMark()  { constructingVMOnThisThread = true; }
        ~ConstructingMark() { constructingVMOnThisThread = false; }
    } constructingMark;

    stackLimit = configuredStackLimit.load(std::memory_order_relaxed);
    callFrameLimit = configuredCallFrameLimit.load(std::memory_order_relaxed);
    cacheModeSetting = configuredCacheMode.load(std::memory_order_relaxed);

    SimpleMarkSweepGC::instance().setVM(this);

    // Debugger stop coordinator for the default domain.  Eager:
    // cooperative stop points must never race a lazy construction.
    stopCoordinator_ = std::make_unique<StopCoordinator>(*this, defaultDomain_);

    assert(sizeof(Value) == sizeof(uint64_t)); // ensure Value is 64bit

    clearRuntimeErrorFlag();
    clearExitFlag();
    exitCodeValue = 0;

    for (auto& counter : opcodeProfileCounts)
        counter.store(0, std::memory_order_relaxed);

    thread = nullptr;
    initString = Value::stringVal(ustring("init"));

    // Pre-hash operator method names for fast dispatch
    auto makeOpHashes = [](const char* sym) -> OperatorHashes {
        return {
            (ustring("operator") + sym).hashCode(),
            (ustring("loperator") + sym).hashCode(),
            (ustring("roperator") + sym).hashCode()
        };
    };
    opHashAdd = makeOpHashes("+");
    opHashSub = makeOpHashes("-");
    opHashMul = makeOpHashes("*");
    opHashDiv = makeOpHashes("/");
    opHashMod = makeOpHashes("%");
    opHashEq  = makeOpHashes("==");
    opHashNe  = makeOpHashes("!=");
    opHashLt  = makeOpHashes("<");
    opHashGt  = makeOpHashes(">");
    opHashLe  = makeOpHashes("<=");
    opHashGe  = makeOpHashes(">=");
    opHashNeg = ustring("uoperator-").hashCode();
    opHashConvString = ustring("operator->string").hashCode();

    // Eagerly load sys & math modules
    registerBuiltinModule(make_ptr<ModuleSys>());
    registerBuiltinModule(make_ptr<ModuleMath>());

    // Register factories for lazy-loaded modules (loaded on first import)
    #ifdef ROXAL_ENABLE_FILEIO
    lazyModuleRegistry.registerFactory("fileio", []{ return make_ptr<ModuleFileIO>(); });
    #endif
    #ifdef ROXAL_ENABLE_GRPC
    lazyModuleRegistry.registerFactory("grpc", []{ return make_ptr<ModuleGrpc>(); });
    #endif
    #ifdef ROXAL_ENABLE_DDS
    lazyModuleRegistry.registerFactory("dds", []{ return make_ptr<ModuleDDS>(); });
    #endif
    #ifdef ROXAL_ENABLE_REGEX
    lazyModuleRegistry.registerFactory("regex", []{ return make_ptr<ModuleRegex>(); });
    #endif
    lazyModuleRegistry.registerFactory("debug", []{ return make_ptr<ModuleDebug>(); });
    #ifdef ROXAL_ENABLE_INSPECT
    lazyModuleRegistry.registerFactory("inspect", []{ return make_ptr<ModuleInspect>(); });
    #endif
    #ifdef ROXAL_ENABLE_SOCKET
    lazyModuleRegistry.registerFactory("socket", []{ return make_ptr<ModuleSocket>(); });
    #endif
    #ifdef ROXAL_ENABLE_AI_NN
    lazyModuleRegistry.registerFactory("ai.nn", []{ return make_ptr<ModuleNN>(); });
    #endif
    #ifdef ROXAL_ENABLE_MEDIA
    lazyModuleRegistry.registerFactory("media", []{ return make_ptr<ModuleMedia>(); });
    #endif
    #ifdef ROXAL_ENABLE_QT
    // qt is a dlopen'd plugin (libroxalqt.so), loaded on first import — not linked in.
    lazyModuleRegistry.registerFactory("qt", []{ return loadQtPluginModule(); });
    #endif
    #ifdef __EMSCRIPTEN__
    // dom needs a browser main thread to proxy to, so it exists only in the
    // wasm build; there is no native equivalent to gate with a feature flag.
    lazyModuleRegistry.registerFactory("dom", []{ return make_ptr<ModuleDom>(); });
    #endif
    #ifdef ROXAL_ENABLE_WEB
    // web needs only a transport: the wasm bridge, or a native host's socket
    // (roxal --web-host). Without one attached, web.expose() refuses.
    lazyModuleRegistry.registerFactory("web", []{ return make_ptr<ModuleWeb>(); });
    #endif

    std::vector<std::string> stagedModulePaths;
    {
        std::lock_guard<std::mutex> lock(configuredModulePathsMutex);
        stagedModulePaths = configuredModulePaths;
    }
    appendModulePaths(stagedModulePaths);
    appendModulePaths(VM::defaultModuleSearchPaths());

    // Execute builtin module script for sys & math
    // Other modules' .rox files are executed during lazy loading
    ptr<Thread> initThread = Thread::create(defaultDomain_, ThreadKind::Init);
    thread = initThread;
    if (!executeBuiltinModuleScript("sys.rox", getBuiltinModuleType(toUnicodeString("sys"))))
        noteInitFailure("the sys module script failed to load");

    // Export pure Roxal functions from sys module to globals
    // (sys predates the module system and registers symbols directly as globals)
    {
        Value sysModule = getBuiltinModuleType(toUnicodeString("sys"));
        auto& sysVars = asModuleType(sysModule)->vars;
        // lshift/rshift are also exported as the module's CLOSURE rather than
        // being separately registered as a global native (addSys skips
        // defineNative when the global already exists).  Roxal has no '<<'/'>>'
        // tokens, so these two are the shift operators, and every other bitwise
        // operator lifts over signals -- reaching them through the closure is
        // what makes 'lshift(sig, 2)' build a node like 'sig & 1' does, instead
        // of silently sampling.  It also makes the bare and 'sys.'-qualified
        // spellings the same function.
        for (const char* name : {"filter", "map", "reduce", "sort", "sorted",
                                 "lshift", "rshift"}) {
            auto maybeFunc = sysVars.load(toUnicodeString(name));
            if (maybeFunc.has_value() && isClosure(maybeFunc.value())) {
                globals.storeGlobal(toUnicodeString(name), maybeFunc.value());
            }
        }

        // sys.platform / sys.features / sys.realtime. Injected here rather than
        // initialized in sys.rox because the module's top level executes BEFORE
        // its @builtin funcs are linked, so no builtin can be called from a
        // module-level initializer. Stored both qualified (sys.platform) and
        // bare (platform) to match how every other sys symbol is reachable.
        {
            auto defineSysConst = [&](const char* name, const Value& v) {
                sysVars.store(toUnicodeString(name), v, /*overwrite=*/true);
                globals.storeGlobal(toUnicodeString(name), v);
            };
#if defined(__EMSCRIPTEN__)
            const char* platform = "wasm";
#elif defined(_WIN32)
            const char* platform = "windows";
#elif defined(__APPLE__)
            const char* platform = "macos";
#else
            const char* platform = "linux";
#endif
            defineSysConst("platform", Value::stringVal(toUnicodeString(platform)));

            // The same string `roxal --version` prints (semver + prerelease +
            // git hash). A script that adapts to the VM it is running on can
            // already ask `platform` and `features`; this answers "which
            // build", which is what a bug report needs.
            defineSysConst("version", Value::stringVal(toUnicodeString(versionString())));

            Value featuresVal = Value::listVal();
            for (const auto& f : featureStrings())
                asList(featuresVal)->append(Value::stringVal(toUnicodeString(f)));
            defineSysConst("features", featuresVal);

            // Latched at VM construction: an embedding host that runs the VM
            // under an RT scheduler must call VM::setRealtimeHost(true) before
            // constructing the instance.
            defineSysConst("realtime", Value::boolVal(isRealtimeHost()));
        }
        // Export suffix functions and types from sys to globals.
        // If registeredSuffixes is empty (module loaded from cache), rebuild
        // it by scanning function annotations for @suffix.
        ObjModuleType* sysMod = asModuleType(sysModule);
        if (sysMod->registeredSuffixes.empty()) {
            sysVars.forEach([&](const VariablesMap::NameValue& nv) {
                if (isClosure(nv.second)) {
                    ObjFunction* fn = asFunction(asClosure(nv.second)->function);
                    for (const auto& annot : fn->annotations) {
                        if (annot->name == "suffix" && annot->args.size() == 1) {
                            if (auto s = dynamic_ptr_cast<ast::Str>(annot->args[0].second))
                                sysMod->registeredSuffixes[s->str] = nv.first;
                        }
                    }
                }
            });
        }
        for (const auto& [suffix, funcName] : sysMod->registeredSuffixes) {
            auto maybeFunc = sysVars.load(funcName);
            if (maybeFunc.has_value())
                globals.storeGlobal(funcName, maybeFunc.value());
        }
        // Also export quantity and _dimension types
        for (const char* name : {"quantity", "_dimension"}) {
            auto maybeType = sysVars.load(toUnicodeString(name));
            if (maybeType.has_value())
                globals.storeGlobal(toUnicodeString(name), maybeType.value());
        }
    }

    if (!executeBuiltinModuleScript("math.rox", getBuiltinModuleType(toUnicodeString("math"))))
        noteInitFailure("the math module script failed to load");
    thread = nullptr;

    // Reset thread ids so the first real VM thread starts at 2
    Thread::resetIdCounter(1);

    // Initialize dataflow engine as builtin actor
    //  NB: the math module creates _vecSignal example, which may have created dataflow instance already
    //      (which is the reason math is eagerly loaded still - the init order appears to impact clock signals)
    dataflowEngine = df::DataflowEngine::instance();
    dataflowEngine->markNetworkModified();
    auto dataflowType = newObjectTypeObj(toUnicodeString("_DataflowEngine"), true);
    Value dataflowTypeVal { Value::objVal(std::move(dataflowType)) };
    dataflowEngineActor = Value::actorInstanceVal(dataflowTypeVal);
    dataflowEngineThread = Thread::create(defaultDomain_, ThreadKind::Dataflow);
    dataflowEngineThread->act(dataflowEngineActor);

    // Start the dataflow engine run loop on its actor thread
    {
        ActorInstance* inst = asActorInstance(dataflowEngineActor);
        CallSpec cs{}; cs.argCount = 0; cs.allPositional = true;
        Value callee { Value::boundNativeVal(dataflowEngineActor, std::mem_fn(&VM::dataflow_run_native), true, nullptr, {}) };
        inst->queueCall(callee, cs, nullptr);
    }

    // Make dataflow engine available as global variable
    globals.storeGlobal(toUnicodeString("_dataflow"), dataflowEngineActor);

    // built-in exception hierarchy
    Value exType = Value::objVal(newObjectTypeObj(toUnicodeString("exception"), false));
    Value runtimeExType = Value::objVal(newObjectTypeObj(toUnicodeString("RuntimeException"), false));
    asObjectType(runtimeExType)->superType = exType;
    Value programExType = Value::objVal(newObjectTypeObj(toUnicodeString("ProgramException"), false));
    asObjectType(programExType)->superType = exType;
    Value condIntType = Value::objVal(newObjectTypeObj(toUnicodeString("ConditionalInterrupt"), false));
    asObjectType(condIntType)->superType = exType;
    // Raised by the Divide/Modulo opcodes on a zero divisor (see
    // VM::raiseZeroDivisionError). Named after Python's ZeroDivisionError.
    Value zeroDivType = Value::objVal(newObjectTypeObj(toUnicodeString("ZeroDivisionError"), false));
    asObjectType(zeroDivType)->superType = runtimeExType;
    // A failure that only means "not now": a service unreachable, or too slow
    // for the caller's deadline.  An async node body failing with one keeps
    // its last outputs instead of failing the run (FuncNode::resumeExecution).
    Value unavailableType = Value::objVal(newObjectTypeObj(toUnicodeString("UnavailableError"), false));
    asObjectType(unavailableType)->superType = runtimeExType;
#ifdef ROXAL_ENABLE_FILEIO
    Value fileIOExceptionTypeVal = Value::objectTypeVal(toUnicodeString("FileIOException"), false);
    asObjectType(fileIOExceptionTypeVal)->superType = runtimeExType;
#endif

    globals.storeGlobal(toUnicodeString("exception"), exType);
    globals.storeGlobal(toUnicodeString("RuntimeException"), runtimeExType);
    globals.storeGlobal(toUnicodeString("ProgramException"), programExType);
    globals.storeGlobal(toUnicodeString("ConditionalInterrupt"), condIntType);

    // AssertionError: raised by a failed `assert`.  A DIRECT subtype of
    // exception, deliberately not of RuntimeException/ProgramException, so a
    // broad `except e :RuntimeException:` in code under test cannot swallow the
    // failure of an assertion about that code.
    Value assertErrType = Value::objVal(newObjectTypeObj(toUnicodeString("AssertionError"), false));
    asObjectType(assertErrType)->superType = exType;
    globals.storeGlobal(toUnicodeString("AssertionError"), assertErrType);
    globals.storeGlobal(toUnicodeString("ZeroDivisionError"), zeroDivType);
    globals.storeGlobal(toUnicodeString("UnavailableError"), unavailableType);
#ifdef ROXAL_ENABLE_FILEIO
    globals.storeGlobal(toUnicodeString("FileIOException"), fileIOExceptionTypeVal);
#endif

    defineBuiltinFunctions();
    defineBuiltinMethods();
    defineBuiltinProperties();
    defineNativeFunctions();

    // Create builtin __conditional_interrupt closure
    {
        Value fn { Value::functionVal(toUnicodeString("__conditional_interrupt"),
                                      toUnicodeString("sys"), toUnicodeString("__internal"), toUnicodeString("internal")) };
        ObjFunction* fnObj = asFunction(fn);
        fnObj->arity = 0;
        fnObj->upvalueCount = 0;

        Value condIntType = globals.load(toUnicodeString("ConditionalInterrupt")).value();
        fnObj->chunk->writeConsant(condIntType, 0, 0);
        fnObj->chunk->write(OpCode::ConstNil, 0, 0);
        CallSpec cs{1};
        auto bytes = cs.toBytes();
        fnObj->chunk->write(OpCode::Call, 0, 0);
        fnObj->chunk->write(bytes[0], 0, 0);
        fnObj->chunk->write(OpCode::Throw, 0, 0);
        fnObj->chunk->write(OpCode::ConstNil, 0, 0);
        fnObj->chunk->write(OpCode::Return, 0, 0);

        conditionalInterruptClosure = Value::closureVal(fn);
        globals.storeGlobal(toUnicodeString("__conditional_interrupt"), conditionalInterruptClosure);
    }

    // Sentinel function for sys.allof / sys.anyof slot wakeups. Each slot
    // registration creates a fresh ObjClosure wrapping this function — see
    // sys.allof/anyof builtin. Dispatch recognises the sentinel by checking
    // closure->function identity. The function body is never executed.
    {
        Value fn { Value::functionVal(toUnicodeString("__combinator_relay"),
                                      toUnicodeString("sys"), toUnicodeString("__internal"), toUnicodeString("internal")) };
        ObjFunction* fnObj = asFunction(fn);
        fnObj->arity = 1;
        fnObj->upvalueCount = 0;
        fnObj->chunk->write(OpCode::ConstNil, 0, 0);
        fnObj->chunk->write(OpCode::Return, 0, 0);
        combinatorRelayFunction = fn;
    }

    // Anything above that failed through runtimeError() (a builtin
    // registration that threw, say) left the error pending; latch it.
    if (hasRuntimeError())
        noteInitFailure("VM initialization failed");
    clearRuntimeErrorFlag();

    vmConstructed_.store(true, std::memory_order_release);

    // Dedicated GC collector thread (ROXAL_GC_DEDICATED_THREAD builds; no-op
    // otherwise).  Spawned only after vmConstructed: the collector frees
    // through vm_->freeObjects() and must never observe a half-built VM.
    SimpleMarkSweepGC::instance().startCollectorThread();

    //CallSpec::testParamPositions();
    //Value::testPrimitiveValues();
    //testObjectValues();
}



void VM::ensureDataflowEngineStopped()
{
    if (dataflowEngine) {
        dataflowEngine->stop();
    } else {
        if (auto engine = df::DataflowEngine::instance(false)) {
            engine->stop();
        }
    }

    if (dataflowEngineThread) {
        dataflowEngineThread->wake();
    }
}



VM::~VM()
{
    // Fallback for hosts that never called shutdown(): runs during
    // __run_exit_handlers with all the static-destruction-order caveats
    // documented on shutdown(). No-op after an explicit shutdown.
    shutdown();
}

void VM::shutdownIfConstructed()
{
    if (vmConstructed_.load(std::memory_order_acquire))
        instance().shutdown();
}

bool VM::constructed()
{
    return vmConstructed_.load(std::memory_order_acquire);
}

void VM::failIfReenteredDuringConstruction()
{
    if (!constructingVMOnThisThread)
        return;
    // Not through the output sink: routing reaches for the VM too.
    std::fputs("fatal: VM::instance() was called while the VM itself was being "
               "constructed (a setup step reached back for the singleton it is "
               "part of); aborting rather than deadlocking\n", stderr);
    std::fflush(stderr);
    std::abort();
}

void VM::noteInitFailure(const std::string& fallback)
{
    if (!initError_.empty())
        return;
    std::string reason;
    if (hasRuntimeError())
        reason = takeRuntimeErrorMessage();
    initError_ = reason.empty() ? fallback : std::move(reason);
}

void VM::shutdown()
{
    if (shutdownComplete_.exchange(true))
        return;

    // Enter bulk-teardown mode: object destructors that must drop Object-backed
    // state early (e.g. ObjSignal clearing its Signal's buffered Value history)
    // consult SimpleMarkSweepGC::isShuttingDown().  Set before requestExit() /
    // dropReferences() run so the whole teardown sees it.
    SimpleMarkSweepGC::instance().setShuttingDown(true);

    // Debugger session teardown: tell the host the session is ending
    // WITHOUT releasing an active motion hold (fail-safe stays with the
    // host), then release any parked threads so the joins below can
    // complete.
    if (stopCoordinator_) {
        stopCoordinator_->notifySessionEnd();
        stopCoordinator_->resumeForShutdown();   // whoever owns the stop
        // Disarm every breakpoint (and release the slow-path demand) while
        // the coordinator is still alive; this also drops the manager's
        // chunk leases, so a later VM in the same process cannot see stale
        // armed state.
        BreakpointManager::instance().clearAllBreakpoints();
        // Join the debug worker BEFORE the index drops its roots and the
        // collector tears down.
        stopCoordinator_->shutdownWorker();
    }
    // Drop the debug index's retained function graphs while the collector
    // and root registry are still alive.
    ModuleDebugIndex::instance().clearAll();

    // GC coordination observability: one line per run, opt-in via
    // ROXAL_GC_STATS=1 (unconditional output would pollute test stdout).
    // Positive soak evidence -- collections occurred, none on a thread that
    // ever held an RT yield-section, skip counts sane.
    if (const char* gcStats = std::getenv("ROXAL_GC_STATS");
        gcStats && *gcStats && *gcStats != '0') {
        auto stats = SimpleMarkSweepGC::instance().coordinationStats();
        if (stats.collections > 0 || stats.rtSectionSkips > 0) {
            std::cout << "[GC] coordination: " << stats.collections
                      << " collections ("
                      << (SimpleMarkSweepGC::instance().dedicatedCollectorEnabled()
                              ? "dedicated collector, "
                              : "inline collector, ")
                      << "last collector tid#" << stats.lastCollectorTid
                      << "), " << stats.rtSectionSkips
                      << " RT cycles yielded";
            if (stats.rtSectionTid != 0) {
                std::cout << "; RT section tid#" << stats.rtSectionTid;
            }
            if (stats.sectionCollectorViolations != 0) {
                std::cout << "  ** " << stats.sectionCollectorViolations
                          << " COLLECTIONS RAN ON A SECTION-HOLDING (RT) THREAD **";
            }
            std::cout << std::endl;
        }
        // Conservative shadow-scan evidence: what a
        // conservative-roots collector would have retained, and whether any
        // parked stack referenced an object the precise roots missed.
        auto shadow = SimpleMarkSweepGC::instance().shadowScanStats();
        if (shadow.collectionsScanned > 0) {
            std::cout << "[GC] "
                      << (SimpleMarkSweepGC::conservativeMarkingEnabled()
                              ? "conservative-scan (marking): "
                              : "shadow-scan: ")
                      << shadow.collectionsScanned
                      << " collections, " << shadow.stacksScanned << " stacks, "
                      << shadow.wordsScanned << " words; hits "
                      << shadow.rawHits << " raw / " << shadow.taggedHits
                      << " tagged (" << shadow.uniqueObjects
                      << " objects last scan); scan-only "
                      << shadow.scanOnlyObjects << " objects / "
                      << shadow.scanOnlyBytes << " bytes; max oracle "
                      << shadow.oracleBuildMaxUs << "us, max scan "
                      << shadow.scanMaxUs << "us" << std::endl;
        }
    }

    // Signal all actor threads to exit the dispatch loop and wait for them
    // before tearing down any state.  Without this, dropReferences() can clear
    // module vars while actor threads are mid-opcode, causing use-after-free.
    // requestExit also stops the dataflow engine and joins all threads.
    requestExit(0);

    // Module-owned threads that are NOT VM Threads (ai.nn's inference
    // workers, for one) are invisible to joinAllThreads.  Quiesce them now,
    // while every object they may be reading is still alive, and before
    // main() can return into the exit handlers that destroy their libraries.
    for (auto& mod : builtinModules) {
        if (mod)
            mod->onShutdown(*this);
    }

    // Drain + join the actor lifecycle thread BEFORE stopping the collector:
    // in-flight actor finalizations must complete (worker joins + instance
    // destruction) while the collector can still reclaim what they release.
    // After this point, any actor retired by the shutdown sweeps is
    // finalized inline on this thread (safe: not a worker).
    ThreadManager::instance().stopLifecycle();

    // Join the dedicated collector (no-op when not running).  From here on
    // the remaining shutdown collections run inline on this thread
    // (collectNowForShutdown below).  Must precede setVM(nullptr) so a final
    // in-flight collection can still free through the VM.
    SimpleMarkSweepGC::instance().stopCollectorThread();

    SimpleMarkSweepGC::instance().setVM(nullptr);

    for (auto moduleTypeVal : ObjModuleType::allModules.get()) {
        ObjModuleType* moduleType = asModuleType(moduleTypeVal);
        if (moduleType) {
            moduleType->dropReferences();
        }
    }
    ObjModuleType::allModules.clear();

    // Clean up dataflow engine actor (engine already stopped by requestExit)
    if (dataflowEngineThread) {
        dataflowEngineThread->join();
        dataflowEngineThread.reset();
    }
    dataflowEngineActor = Value::nilVal();


    globals.forEach([](const VariablesMap::NameValue& nv) {
        auto value = nv.second;
        if (isClosure(value)) {
            auto closure = asClosure(value);
            closure->upvalues.clear();
            asFunction(closure->function)->moduleType = Value::nilVal();
            asFunction(closure->function)->paramDefaultFunc.clear();
        }
        if (isFunction(value)) {
            asFunction(value)->clear();
        }
    });

    globals.clearGlobals();

    initString = Value::nilVal();

    for (auto& entry : builtinMethods) {
        for (auto& method : entry.second) {
            method.second.defaultValues.clear();
            method.second.declFunction = Value::nilVal();
        }
    }
    builtinMethods.clear();

    // Call unloading hook for all loaded modules before clearing
    for (auto& mod : builtinModules) {
        if (mod)
            mod->onModuleUnloading(*this);
    }
    // The module instances must go now (their destructors drop their module
    // types, which the final collections below free), so collect their
    // shutdown-complete actions first.
    std::vector<std::function<void()>> shutdownCompleteActions;
    for (auto& mod : builtinModules) {
        if (mod) {
            if (auto action = mod->shutdownCompleteAction())
                shutdownCompleteActions.push_back(std::move(action));
        }
    }
    builtinModules.clear();
    lazyModuleRegistry.clear();

    // Release the host event loop now, while the host's/plugin's own static
    // state is still alive — its implementation lives outside libroxal, and
    // destroying it from the singleton's exit-handler-time destructor is
    // exactly the cross-library ordering hazard shutdown() exists to avoid.
    // (The qt module already nulls it in onModuleUnloading; this covers hosts
    // that installed a loop without a module hook.)
    hostEventLoop_.reset();

    conditionalInterruptClosure = Value::nilVal();
    combinatorRelayFunction = Value::nilVal();
    if (replSession_) {
        ReplSessionValues& values = replSession_->roots.get();
        values.module = Value::nilVal();
        values.lastResult = Value::nilVal();
        replSession_->compiler.reset();
        replSession_->thread.reset();
    }
    // A host may still have an attached driver with pending/active roots.
    // Clearing it here runs its cancellation while the object graph and the
    // collector are still alive.
    shutdownEmbeddedRuntime();


    // Drop the cross-compiler user-module registry's strong Value refs before
    // freeObjects(). Otherwise its destructor runs after VM destruction has
    // already freed the underlying ObjModuleType objects, and ~Value() decRefs
    // freed memory.
    {
        std::lock_guard<std::mutex> guard(userModuleRegistryMutex);
        userModuleRegistry.clear();
    }

    // Same concern for the session's compiler — its importedModules map holds
    // strong Value refs, so it is destroyed before freeObjects().  The
    // session's own Values were cleared above.
    if (replSession_)
        replSession_->compiler.reset();

    if (dataflowEngine)
        dataflowEngine->clear();


    // Release the main thread before final garbage collection so any
    // objects referenced through its stacks and handlers can be reclaimed
    thread.reset();

    // Release REPL thread resources before reporting potential leaks
    replThread.reset();

    // Flush any reference-counted objects before performing a final tracing
    // collection so we do not enqueue the same object twice.
    freeObjects();

    // With no mutator threads remaining, force a final GC cycle so any
    // objects kept alive only by cycles are discovered before we report
    // leaks under DEBUG_TRACE_MEMORY.
    SimpleMarkSweepGC& shutdownCollector = SimpleMarkSweepGC::instance();
    while (shutdownCollector.collectNowForShutdown() > 0) {
        freeObjects();
    }

    // Final cleanup pass for any objects that became unreferenced during destructor
    freeObjects();

    // ensure all threads are gone before reporting
    joinAllThreads();

    // Library-level state that must not wait for the exit handlers (ORT's
    // environment: destroyed from __run_exit_handlers, its CUDA provider's
    // teardown read memory another handler had already freed).
    for (auto& action : shutdownCompleteActions)
        action();

    #ifdef DEBUG_TRACE_MEMORY
    // Final attempt to release any objects that might still be pending
    freeObjects();
    size_t activeThreads = threads.size();
    if (activeThreads > 0)
        std::cout << "== active threads: " << activeThreads << std::endl;
    outputAllocatedObjs();
    #endif
}


void VM::setDisassemblyOutput(bool outputBytecodeDisassembly)
{
    this->outputBytecodeDisassembly = outputBytecodeDisassembly;
}

void VM::appendModulePaths(const std::vector<std::string>& modulePaths)
{
    // insert into modulePaths, except if already present

    for (const std::string& path : modulePaths) {
        if (std::find(this->modulePaths.begin(), this->modulePaths.end(), path) == this->modulePaths.end()) {
            this->modulePaths.push_back(path);
            #ifdef ROXAL_ENABLE_GRPC
            if (grpcModule)
                grpcModule->addProtoPath(path);
            #endif
        }
    }
}

void VM::setModulePaths(std::vector<std::string> paths)
{
    // Not while a compilation reads the list.
    std::lock_guard<std::mutex> preparation(preparationMutex_);
    #ifdef ROXAL_ENABLE_GRPC
    if (grpcModule)
        for (const auto& path : paths)
            if (std::find(modulePaths.begin(), modulePaths.end(), path) == modulePaths.end())
                grpcModule->addProtoPath(path);
    #endif
    modulePaths = std::move(paths);
}

// See the declaration in VM.h.  Out-of-line with an opaque pointer so VM.h
// doesn't need SimpleMarkSweepGC.h (nested ExternalParticipant can't be
// forward-declared).
ScopedGCMutatorCover::ScopedGCMutatorCover()
{
    if (!SimpleMarkSweepGC::currentThreadIsExternalParticipant()
        && !SimpleMarkSweepGC::inGCYieldSectionOnThisThread()
        && !(VM::thread && VM::thread->execute_depth > 0)) {
        participant_ = new SimpleMarkSweepGC::ExternalParticipant(
            SimpleMarkSweepGC::instance());
    }
}

ScopedGCMutatorCover::~ScopedGCMutatorCover()
{
    delete static_cast<SimpleMarkSweepGC::ExternalParticipant*>(participant_);
}

void VM::setScriptArguments(const std::vector<std::string>& args)
{
    // Host-entry mutator: allocates Values and stores globals outside
    // execute() -- cover so a concurrent collection can't sweep the fresh
    // allocations before the store roots them.
    ScopedGCMutatorCover gcCover;

    scriptArguments = args;

    // Update the global 'args' list
    std::vector<Value> argValues;
    argValues.reserve(args.size());
    for (const auto& arg : args) {
        argValues.push_back(Value::stringVal(toUnicodeString(arg)));
    }
    globals.storeGlobal(toUnicodeString("args"), Value::listVal(argValues));
}

void VM::setCacheMode(CacheMode mode)
{
    cacheModeSetting = mode;
}

bool VM::cacheReadsEnabled() const
{
    return cacheModeSetting == CacheMode::Normal;
}

bool VM::cacheWritesEnabled() const
{
    return cacheModeSetting != CacheMode::NoCache;
}







// Execute a program previously prepared by stageProgramSync(), with the
// synchronous-execution bracketing and teardown.  Split out so a debug
// transport adapter can compile at launch (breakpoints then verify against
// the compiled module) and start execution at configurationDone.  Must be
// called on the same thread that prepared it.
ExecutionStatus VM::stageProgramSync(std::istream& source, ProgramOptions options)
{
    // Execution ownership belongs to the driver once a host has attached one.
    if (embeddedRuntimeAttached_.load(std::memory_order_acquire))
        return ExecutionStatus::Busy;

    // The launch runs in the default domain, so that is the flag to start
    // clean -- not the domain this thread happens to have bound.
    clearDefaultDomainRuntimeError();
    PrepareProgramResult prepared = prepareProgram(source, std::move(options));
    // A shut-down VM compiled nothing, so it is not a CompileError: Busy is
    // the status that says no work was done and the VM is not yours to run.
    if (prepared.status == PrepareStatus::ShuttingDown)
        return ExecutionStatus::Busy;
    if (prepared.status == PrepareStatus::InitFailed)
        return ExecutionStatus::InitFailed;
    if (prepared.status != PrepareStatus::Ready)
        return ExecutionStatus::CompileError;
    return activatePrepared(std::move(prepared.program));
}



ExecutionStatus VM::executeProgramSync(std::istream& source, ProgramOptions options)
{
    // Cover the whole thing: compile, execute (which parks at its own
    // safepoints), and the post-execution teardown, which touches GC state.
    ScopedGCMutatorCover gcCover;

    const ExecutionStatus prepared = stageProgramSync(source, std::move(options));
    if (prepared != ExecutionStatus::OK)
        return prepared;
    return executeStagedSync();
}

ExecutionStatus VM::executeStagedSync()
{
    ScopedGCMutatorCover gcCover;
    markMainThread();
    if (stopCoordinator_)
        stopCoordinator_->beginExecution();

    for (auto& mod : builtinModules) {
        if (mod) mod->onScriptStart(*this);
    }

    // Execute directly on the host thread
    ExecutionStatus result = ExecutionStatus::OK;
    try {
        auto [execResult, value] = execute();
        // Teardown below is only for TERMINAL statuses.  A suspended status
        // surfacing here (Paused: non-RT threads normally park inside
        // execute(); Yielded: only possible from an RT-flagged misconfigured
        // run() thread) must NOT fall through to joinAllThreads/freeObjects
        // -- re-enter instead; the debug entry gate parks a paused thread,
        // so this does not spin.
        while (isSuspended(execResult)) {
            auto [r2, v2] = execute();
            execResult = r2;
        }
        result = execResult;
    } catch (...) {
        // Ensure cleanup runs even if execute() throws (e.g. from queueCall
        // runtime errors).  Without this, joinAllThreads/thread.reset are
        // skipped, causing static/thread_local destruction order issues.
        joinAllThreads();
        for (auto& mod : builtinModules) {
            if (mod) mod->onScriptComplete(*this);
        }
        thread.reset();
        freeObjects();
        throw;
    }

    // Join any other threads spawned during execution (actors, etc.)
    ExecutionStatus joinResult = joinAllThreads();

    if (joinResult != ExecutionStatus::OK || hasRuntimeError())
        result = ExecutionStatus::RuntimeError;

    if (isExitRequested())
        result = ExecutionStatus::OK;

    #if defined(DEBUG_TRACE_EXECUTION)
    // globals dump disabled (VariablesMap API changed)
    #endif

    // Let host-UI modules (e.g. qt) tear down their native resources here, while
    // the VM and platform are still alive. Destroying GUI toolkit objects at the
    // VM destructor (atexit) crashes — their platform/thread-local state is gone.
    for (auto& mod : builtinModules) {
        if (mod) mod->onScriptComplete(*this);
    }

    thread.reset();
    freeObjects();

    // Nothing of this run may reach the next launch: the failure is in
    // `result` (and its text in the domain's error message), and a flag left
    // set would fail whichever launch next runs in the default domain before
    // its first statement.  finalizeRunRecord does the same for a driven run.
    clearDefaultDomainRuntimeError();

    return result;
}




AttachDriverResult VM::attachEmbeddedRuntime(DriverOptions options)
{
    AttachDriverResult result;
    if (shutdownComplete_.load(std::memory_order_acquire)) {
        result.status = AttachStatus::ShuttingDown;
        return result;
    }
    if (embeddedRuntimeAttached_.load(std::memory_order_acquire)) {
        // Unique per VM: a second driver would break the single-driver
        // contract that Busy semantics and the debugger stop protocol assume.
        result.status = AttachStatus::AlreadyAttached;
        result.runtime = embeddedRuntime_.get();
        return result;
    }
    embeddedRuntime_ = std::make_shared<EmbeddedRuntime>(*this, options);
    embeddedRuntimeAttached_.store(true, std::memory_order_release);
    result.status = AttachStatus::Attached;
    result.runtime = embeddedRuntime_.get();
    return result;
}

DetachStatus VM::detachEmbeddedRuntime()
{
    if (!embeddedRuntimeAttached_.load(std::memory_order_acquire))
        return DetachStatus::NotAttached;
    if (embeddedRuntime_ && embeddedRuntime_->hasUnfinalizedRun()) {
        // A claimed run is the driver's, and a handed-over run belongs to
        // whichever waiter finalizes it; tearing either record out from under
        // its owner is not a detach, it is a crash.
        return DetachStatus::RunActive;
    }
    // Cancels anything still pending and clears its roots while the collector
    // is alive (see EmbeddedRuntime::cancelPendingForShutdown).
    embeddedRuntimeAttached_.store(false, std::memory_order_release);
    embeddedRuntime_.reset();
    return DetachStatus::Detached;
}

void VM::shutdownEmbeddedRuntime()
{
    if (!embeddedRuntime_)
        return;
    embeddedRuntimeAttached_.store(false, std::memory_order_release);
    // The runtime's destructor cancels pending and active runs and clears
    // their roots under mutator coverage.
    embeddedRuntime_.reset();
}

PrepareProgramResult VM::prepareProgram(std::istream& source,
                                        ProgramOptions options)
{
    PrepareProgramResult result;

    // Order matters, and the destruction order matters more.  Deferral first
    // so no tracing collection begins while the compiler holds Values in C++
    // locals; mutator coverage second so those locals are scanned if one is
    // already in flight; the compiled result is moved into the record's root
    // BEFORE either scope unwinds.
    //
    // The caller's options carry Values too -- imports and prelude receivers
    // -- and a by-value parameter is destroyed AFTER a function's locals,
    // i.e. after these scopes.  So they are moved into a local declared
    // below the scopes, which dies before them on every return path,
    // including the failures.  (A caller that still holds Values once the
    // VM has shut down is beyond what any cover can protect.)
    SimpleMarkSweepGC::CollectionDeferralScope deferCollection;
    ScopedGCMutatorCover gcCover;
    ProgramOptions opts = std::move(options);

    // Refuse before allocating a record: preparation is the long, off-driver
    // step, so it is the one most likely to be entered while the VM is going
    // away.  Reporting it here means a host never gets a Ready program it
    // can only discover is unusable at submit().
    if (shutdownComplete_.load(std::memory_order_acquire)) {
        result.status = PrepareStatus::ShuttingDown;
        return result;
    }
    // A VM that failed to set itself up compiles nothing: a program built
    // on a half-registered sys module would fail later and more obscurely.
    if (initFailed()) {
        result.status = PrepareStatus::InitFailed;
        result.diagnostics.message = initError_;
        return result;
    }

    // One compilation at a time per VM (see preparationMutex_).
    std::lock_guard<std::mutex> preparation(preparationMutex_);

    auto record = std::make_unique<PreparedExecutionRecord>();
    record->sourceName = opts.sourceName;
    record->completion = opts.completion;
    record->stopOnEntry = opts.stopOnEntry;

    // With imports, the program's module type is created up front and each
    // import's vars copied in, so unqualified names resolve against them
    // during compilation.  The file cache is bypassed in that mode: a cached
    // closure embeds a reference to a frozen module that was never
    // pre-populated.
    Value existingModule = Value::nilVal();
    if (!opts.imports.empty()) {
        std::filesystem::path namePath(opts.sourceName);
        ustring moduleName = toUnicodeString(
            namePath.stem().filename().string());
        auto modObj = newModuleTypeObj(moduleName);
        ObjModuleType* modPtr = modObj.get();
        existingModule = Value::objVal(std::move(modObj));

        // A compiled top-level closure holds only a WEAK ref to its module,
        // so the global list is what keeps the type alive once this frame
        // returns.  Modules created through enterModuleScope's normal path
        // are pushed here too.
        ObjModuleType::allModules.push_back(existingModule);

        for (const auto& imp : opts.imports) {
            if (!isModuleType(imp)) continue;
            asModuleType(imp)->vars.forEach(
                [&](const VariablesMap::NameValue& nv) {
                    // overwrite=false: a name the script imports/declares
                    // for itself wins (matches `import X.*` precedence).
                    const int32_t hash = nv.first.hashCode();
                    if (!modPtr->vars.exists(hash))
                        modPtr->importedVars.insert(hash);
                    modPtr->vars.store(hash, nv.first,
                                       nv.second, /*overwrite=*/false);
                });
        }
    }

    Value function { Value::nilVal() }; // ObjFunction
    try {
        RoxalCompiler compiler {};
        compiler.setOutputBytecodeDisassembly(outputBytecodeDisassembly);
        compiler.setCacheReadEnabled(cacheReadsEnabled());
        compiler.setCacheWriteEnabled(cacheWritesEnabled());
        compiler.setModulePaths(modulePaths);
        compiler.setModuleResolverVM(this);
        compiler.setImportNames(opts.importNames);

        // A cached program would carry the imports of the run that compiled
        // it, so a program with importNames neither reads nor writes the cache.
        std::filesystem::path cacheSourcePath;
        if (!opts.sourceName.empty() && existingModule.isNil() && opts.importNames.empty()) {
            try {
                std::filesystem::path namePath(opts.sourceName);
                if (namePath.has_extension() && namePath.extension() == ".rox")
                    cacheSourcePath = std::filesystem::canonical(
                        std::filesystem::absolute(namePath));
            } catch (...) {
                cacheSourcePath.clear();
            }
        }

        bool loadedFromCache = false;
        if (!cacheSourcePath.empty()) {
            Value cached = compiler.loadFileCache(cacheSourcePath);
            if (cached.isNonNil()) {
                function = cached;
                loadedFromCache = true;
            }
        }

        if (!loadedFromCache) {
            function = compiler.compile(source, opts.sourceName,
                                        existingModule);
            if (!function.isNil() && !cacheSourcePath.empty())
                compiler.storeFileCache(cacheSourcePath, function);
        }

    } catch (std::exception& e) {
        result.status = PrepareStatus::CompileError;
        result.diagnostics.message = e.what();
        return result;
    }

    if (function.isNil()) {
        result.status = PrepareStatus::CompileError;
        return result;
    }

    // Publish into the record's root while still covered and still deferred.
    ExecutionRootValues values;
    values.closure = Value::closureVal(function);
    // Strong: the closure's own link to its module is weak.
    values.module = existingModule.isNonNil()
                        ? existingModule
                        : asFunction(function)->moduleType.strongRef();
    values.imports = std::move(opts.imports);
    values.preludes = std::move(opts.preludes);
    record->roots = std::move(values);

    result.program = PreparedProgram(std::move(record));
    result.status = PrepareStatus::Ready;
    return result;
}

SliceResult VM::driveRunSlice(RunRecord& run, TimeDuration budget)
{
    SliceResult slice;
    slice.runId = run.id;
    // Every failure of the run goes through here, so the reason always
    // reaches the handle: the flag says THAT it failed, this says why.
    auto fail = [&](std::string why) -> SliceResult {
        if (why.empty())
            why = "execution failed";
        if (run.control) {
            std::lock_guard<std::mutex> lock(run.control->mutex_);
            run.control->diagnostic_ = std::move(why);
        }
        run.phase = RunPhase::Finished;
        slice.state = SliceState::ExecutionFailed;
        return slice;
    };
    if (run.phase == RunPhase::Finished) {
        slice.state = SliceState::Idle;
        slice.runId = 0;
        return slice;
    }

    // Yield out of a pending or in-progress collection BEFORE taking the
    // mutator cover: constructing the cover enters the collection barrier,
    // and a collection already in progress holds it for its whole
    // mark+sweep -- so a slice that took the cover first would block for
    // that duration, which is exactly what a slice promises never to do.
    // execute() repeats this check for the interpretation phase; this one
    // guards activation and the prelude steps, which never reach execute().
    if ((SimpleMarkSweepGC::inGCYieldSectionOnThisThread()
         || (run.thread && run.thread->rtYieldOnGC))
        && (SimpleMarkSweepGC::instance().isCollectionRequested()
            || SimpleMarkSweepGC::instance().isCollectionInProgress())) {
        slice.state = SliceState::Yielded;
        return slice;
    }

    ScopedGCMutatorCover gcCover;
    const ExecutionRootValues& values = run.prepared->roots.get();

    // ---- Activation ------------------------------------------------------
    // Binding, hook invocation and frame pushes happen here rather than at
    // submission: the run's Roxal thread must belong to the thread that will
    // execute it.
    if (run.phase == RunPhase::Activate) {
        if (ReplSessionState* session = run.prepared->session) {
            // A fragment runs on its SESSION's thread: handlers and actors an
            // earlier fragment registered belong to that thread and must be
            // serviced by whichever thread runs this one.  A fresh thread per
            // fragment would strand them.
            if (!session->thread) {
                session->ensureDomain();
                session->thread = Thread::create(session->domain, ThreadKind::Repl);
                threads.store(session->thread->id(), session->thread);
                replThread = session->thread;
            }
            run.thread = session->thread;
            thread = run.thread;
            // The claim is the execution's from here: finalizeRunRecord
            // releases it, and the record's destructor must no longer.
            run.prepared->fragmentClaimHeld = false;
            // A line abort that raced the previous line's end belonged to no
            // line: it must not end this one.  Then this line is the one an
            // exit() in the session ends.  Atomics only (RT-safe); the
            // finalizer clears lineRunning.
            session->domain->interrupts().fetch_and(
                ~uint32_t(ExecutionDomain::IntrLineAbort));
            session->domain->lineRunning.store(true, std::memory_order_release);
        } else {
            // A fresh program gets its own domain: its actors inherit it, its
            // error and exit flags are its own, and finalization joins only
            // it.  Nothing owns the domain but its threads -- it dies with
            // the last of them.
            run.thread = Thread::create(make_ptr<ExecutionDomain>(), ThreadKind::Main);
            threads.store(run.thread->id(), run.thread);
            thread = run.thread;
        }
        // The run's main thread is now known; a host's debug transport needs
        // it for stop events whose discovering thread is unknown.
        if (run.control)
            run.control->mainThreadId_.store(thread->id(), std::memory_order_release);
        markMainThread();
        // The debugger follows the active user execution: stop state lives
        // on the domain, so the run (or session) being activated starts
        // clean, and a stop on it never reaches the other domains.
        if (stopCoordinator_) {
            stopCoordinator_->rebind(thread->domain);
            stopCoordinator_->beginExecution();
        }
        run.phase = RunPhase::Preludes;
        run.nextPrelude = 0;
    } else {
        // Re-bind: the driver's thread-local is the run's own thread for the
        // whole of its life, but another entry point may have moved it.
        thread = run.thread;
    }

    // A host asked this run to end (EmbeddedRuntime::requestExit).  Applied
    // here, on the driver, once the run has a thread and a domain: the host
    // never touches either, it only leaves the code in the record.  Ordering
    // the wake before the phase dispatch below is what lets a thread blocked
    // in a wait fall out of it in this same slice.
    //
    // A FRAGMENT is ended right here instead, without executing anything:
    // its domain is the session's, and raising the domain's exit would end
    // the session's actors with the line (and leave the flag set for every
    // later line).  The line's code is recorded on the run; its frames stay
    // where they are until the finalizer -- off the driver -- unwinds them.
    // Its thread is not blocked in anything: a driven thread only ever
    // waits by yielding.
    if (const int code = run.exitRequest.exchange(RunRecord::kNoExitRequest,
                                                  std::memory_order_acq_rel);
        code != RunRecord::kNoExitRequest) {
        if (run.prepared->session) {
            run.lineExitCode = code;
            run.phase = RunPhase::Finished;
            slice.state = SliceState::ExecutionEnded;
            return slice;
        }
        requestDomainExit(*thread->domain, code);
    }

    // A runtime error held back for the debugger (deferFatalForDebugger):
    // paused while its stop is in force; once released, its teardown runs
    // now -- the run fails with it, or ends if an exit was asked meanwhile.
    if (thread->deferredFatal.active) {
        if (stopCoordinator().stopFormingOrActive()) {
            slice.state = SliceState::DebugPaused;
            return slice;
        }
        const Thread::DeferredFatal df = thread->deferredFatal;
        thread->deferredFatal = Thread::DeferredFatal{};
        if (isExitRequested() && !run.prepared->session) {
            resetStack();
            run.phase = RunPhase::Finished;
            slice.state = SliceState::ExecutionEnded;
            return slice;
        }
        publishRuntimeErrorAndWake();
        emitRuntimeErrorDiagnostic(df.text, df.file, df.line, df.col);
        resetStack();
        return fail(takeRuntimeErrorMessage());
    }

    // The body has returned; hand the run over.  Nothing is executed in this
    // slice -- the transition is the work.
    if (run.phase == RunPhase::MainReturned) {
        run.phase = RunPhase::Finished;
        slice.state = SliceState::ExecutionEnded;
        return slice;
    }

    const TimePoint deadline = TimePoint::currentTime() + budget;
    std::pair<ExecutionStatus, Value> result { ExecutionStatus::OK, Value::nilVal() };

    // ---- Preludes, one bounded step at a time ----------------------------
    if (run.phase == RunPhase::Preludes) {
        if (!run.prepared->session && !thread->frames.empty()) {
            // A prelude yielded mid-way on an earlier slice; resume it.  Never
            // for a fragment: it has no preludes, and frames on its session's
            // thread would be an earlier line's, which must not run again.
            result = execute(deadline);
        } else if (run.nextPrelude < values.preludes.size()) {
            const PreludeCall& prelude = values.preludes[run.nextPrelude];
            ++run.nextPrelude;
            resetStack();
            result = invokeMethod(prelude.receiver, prelude.method, {}, deadline);
        } else {
            // Preludes done.  NOW the user's program starts, and that is what
            // the module start hooks announce: preludes are the host's own
            // pre-setup, run before the hooks on every launch path, so a hook
            // sees the world the body will see (the simulator bound, say)
            // and a debugger armed by a hook never sees the plumbing.  A
            // fragment fires none -- it is a continuation of its session, not
            // a launch.
            //
            // A hook that throws fails the run, published once like any other
            // failure.  The phase advances first so no slice re-runs them.
            if (!run.prepared->session) {
                try {
                    for (auto& mod : builtinModules)
                        if (mod) mod->onScriptStart(*this);
                } catch (const std::exception& e) {
                    const std::string why = std::string("onScriptStart failed: ") + e.what();
                    emitDiagnostic(why, OutputSeverity::Error, "embed");
                    return fail(why);
                } catch (...) {
                    const std::string why = "onScriptStart failed: unknown exception";
                    emitDiagnostic(why, OutputSeverity::Error, "embed");
                    return fail(why);
                }
            }
            // A debugger launch with stopOnEntry: arm a step-in on this run's
            // thread now, after the preludes and the start hooks, so the
            // FIRST USER STATEMENT publishes the entry stop -- never host
            // plumbing.  Same arming the synchronous adapter performs on its
            // staged thread.
            if (run.prepared->stopOnEntry && stopCoordinator_) {
                thread->debugStepMode = Thread::DebugStepMode::In;
                thread->debugStepActivation = 0;
                thread->debugStepOriginIndex = 0;
                stopCoordinator_->addSlowPathDemand();
            }
            // Push the body and fall through to run it with whatever budget
            // is left.
            resetStack();
            const Value closureValue = values.closure;
            push(closureValue);
            if (!call(asClosure(closureValue), CallSpec(0)))
                return fail(takeRuntimeErrorMessage());
            run.phase = RunPhase::Body;
            result = execute(deadline);
        }
    } else if (run.phase == RunPhase::Body) {
        result = execute(deadline);
    }

    // ---- Classify -------------------------------------------------------
    // A runtime error held back for the debugger: the slice ends as a
    // debugger pause with the frames intact (see deferFatalForDebugger).
    if (result.first == ExecutionStatus::RuntimeError && thread->deferredFatal.active) {
        slice.state = SliceState::DebugPaused;
        return slice;
    }
    // A fragment ended by exit() (typed in it, or raised elsewhere in its
    // session) returned from execute() at the exit guard with its frames
    // still on the session's thread.  The line is over; the session is not.
    // Take the code and clear the bits now -- bit-targeted, RT-safe -- so no
    // later line or session actor ever sees them; the finalizer unwinds the
    // frames.  A runtime error that landed first still fails the line.
    if (run.prepared->session) {
        if (const int code = takeLineEnd(*thread->domain); code != kNoLineEnd
            && result.first != ExecutionStatus::RuntimeError) {
            run.lineExitCode = code;
            run.phase = RunPhase::Finished;
            slice.state = SliceState::ExecutionEnded;
            return slice;
        }
    }
    // A program's exit() surfaces through the call path as a failed call,
    // exactly as on the synchronous path, which corrects it the same way
    // after execute() returns: the program EXITED, it did not fail.  Its
    // threads were woken with the flag and will end; the body is treated as
    // returned and the run is handed over like any other.
    else if (isExitRequested())
        result.first = ExecutionStatus::OK;

    switch (result.first) {
    case ExecutionStatus::Yielded:
        // Blocked is a yield the host can schedule around: report when the
        // thread could next make progress.  Read from OUR thread-local, which
        // is this run's own thread.
        if (isBlocked()) {
            slice.state = SliceState::Blocked;
            const TimePoint until = blockedUntil();
            if (until != TimePoint::max())
                slice.retryAt = until;
        } else {
            slice.state = SliceState::Yielded;
        }
        return slice;

    case ExecutionStatus::Paused:
        slice.state = SliceState::DebugPaused;
        return slice;

    case ExecutionStatus::Busy:
        // A synchronous run owns the VM; nothing was done.
        slice.state = SliceState::Yielded;
        return slice;

    case ExecutionStatus::OK:
        if (run.phase == RunPhase::Preludes)
            return { SliceState::Yielded, run.id, std::nullopt };   // next prelude next slice
        // The body returned.  Publish the terminal value into the record's
        // already-registered slot BEFORE this frame's cover ends: on wasm the
        // C++ local may live only in a register, and nothing else roots it.
        run.prepared->roots.get().terminalValue = result.second;
        if (run.prepared->completion == CompletionPolicy::ExecutionDomainQuiescent
            && run.phase == RunPhase::Body) {
            // Not terminal yet under this policy: the launch's own threads
            // have to end too.  They do not end on their own -- an actor
            // waits for work until it is asked to quit -- so the quit-and-join
            // belongs to the finalizer, where unbounded work is allowed.  The
            // driver publishes the body's return and hands over on the next
            // slice.
            run.phase = RunPhase::MainReturned;
            slice.state = SliceState::MainReturned;
            return slice;
        }
        run.phase = RunPhase::Finished;
        slice.state = SliceState::ExecutionEnded;
        return slice;

    case ExecutionStatus::CompileError:
    case ExecutionStatus::RuntimeError:
    default:
        return fail(takeRuntimeErrorMessage());
    }
}

bool VM::finalizeRunRecord(RunRecord& run, bool failed)
{
    // The waiter has already won the exactly-once claim, and the driver has
    // stopped touching this run.  Coverage starts here, after the claim, not
    // around the wait.
    ScopedGCMutatorCover gcCover;

    // The run's own thread is what module hooks expect to be current.
    if (run.thread)
        thread = run.thread;

    // A fragment is a continuation of its session: its threads, handlers and
    // actors may outlive it on purpose, and it is not a script start/complete
    // pair.  So neither the join nor the program hooks apply to one.
    const bool fragment = run.prepared && run.prepared->session != nullptr;
    if (!fragment) {
        // Quit and join what the launch started.  Actor threads wait for work
        // until asked to stop, so this is where the domain actually becomes
        // quiescent -- and it is unbounded, which is why it is not in a slice.
        joinDomainThreads(run.thread && run.thread->domain
                              ? run.thread->domain->id() : defaultDomain_->id());

        // Every module gets its completion hook even if an earlier one
        // throws; the failure is reported and the run finalizes as failed.
        // Aborting here would leave the run's Values rooted and its control
        // parked in Finalizing forever.
        for (auto& mod : builtinModules) {
            if (!mod) continue;
            try {
                mod->onScriptComplete(*this);
            } catch (const std::exception& e) {
                emitDiagnostic(std::string("onScriptComplete failed: ") + e.what(),
                               OutputSeverity::Error, "embed");
                failed = true;
            } catch (...) {
                emitDiagnostic("onScriptComplete failed: unknown exception",
                               OutputSeverity::Error, "embed");
                failed = true;
            }
        }
    }

    // Nothing of this run may reach the next submission.  The error flag is
    // per-VM and a failed run would otherwise make the next launch look like
    // it failed before running a statement.
    if (failed)
        clearRuntimeErrorFlag();

    // The terminal value outlives the run as TEXT: a bounded, side-effect-free
    // rendering (no user code, no waits) copied onto the control, readable
    // from the handle even after the VM is gone.  Rendered here, on the
    // finalizer, which owns the record's roots and is covered.
    if (run.prepared && run.control) {
        const std::string rendered =
            renderValue(run.prepared->roots.get().terminalValue);
        std::lock_guard<std::mutex> lock(run.control->mutex_);
        run.control->result_ = rendered;
    }

    // A line that did not return -- interrupted, exit() typed in it, or
    // failed -- leaves the session's thread mid-statement.  The line is over
    // and the session lives on, so put its thread back to idle here, on the
    // finalizer (non-RT, covered, the driver done with the run): what the
    // line spawned survives, the line's own frames do not.
    if (fragment && run.thread) {
        // No line runs from here: an exit() raised in the session now ends
        // nothing.  One that raced in first is taken with the unwind (the
        // driver's own take may not have seen it).
        run.thread->domain->lineRunning.store(false, std::memory_order_release);
        takeLineEnd(*run.thread->domain);
        if (failed || run.lineExitCode.has_value())
            unwindSessionLine(*run.thread);
    }

    // The exit code, if the program exited: read off its domain before the
    // domain goes with its last thread.  A fragment reports its OWN code --
    // the session's domain is shared by every line, and its value is reset
    // so no later line can report it.
    if (fragment) {
        if (run.control)
            run.control->exitCode_.store(run.lineExitCode.value_or(0),
                                         std::memory_order_release);
        if (run.thread && run.thread->domain)
            run.thread->domain->exitCode.store(0, std::memory_order_release);
    } else if (run.control && run.thread && run.thread->domain) {
        run.control->exitCode_.store(run.thread->domain->exitCode.load(std::memory_order_acquire),
                                     std::memory_order_release);
    }

    // Retire the launch's module.  Every compiled module is pinned in
    // ObjModuleType::allModules so weak closure links can find it; for a
    // fresh program that pin outlived the program, and repeated launches
    // grew it without bound.  With the domain quiescent none of the run's
    // threads can reach the module any more.  The dataflow engine outlives
    // the run and may still hold a node of this script: its body finds the
    // module gone and the node is dropped (FuncExecResult::Retired).  A
    // fragment's module is the session's, and imports are canonical in the
    // user-module registry -- neither is touched.
    if (!fragment && run.prepared) {
        const Value moduleVal = run.prepared->roots.get().module;
        if (isModuleType(moduleVal)) {
            ObjModuleType* target = asModuleType(moduleVal);
            ObjModuleType::allModules.erase_if([target](const Value& v) {
                return isModuleType(v) && asModuleType(v) == target;
            });
        }
    }

    // Release references; do NOT sweep.  Object destruction belongs to the
    // collector and reclaimer, and calling that machinery from an arbitrary
    // waiter is how a run finalizer ends up destroying objects another thread
    // is still walking.
    if (run.prepared) {
        ExecutionRootValues& values = run.prepared->roots.get();
        values.closure = Value::nilVal();
        values.module = Value::nilVal();
        values.imports.clear();
        values.preludes.clear();
        values.terminalValue = Value::nilVal();
    }
    if (run.prepared && run.prepared->session) {
        run.prepared->session->forgetFragmentRun(run.id);
        run.prepared->session->fragmentInFlight.store(false, std::memory_order_release);
    }
    run.thread.reset();
    thread.reset();
    return failed;
}

int VM::takeLineEnd(ExecutionDomain& domain)
{
    constexpr uint32_t kLineEnd = ExecutionDomain::IntrLineAbort | ExecutionDomain::IntrExit;
    // Plain load first: this runs after every driven slice of a line, and the
    // common answer is "no".
    if ((domain.interrupts().load(std::memory_order_acquire) & kLineEnd) == 0)
        return kNoLineEnd;
    const uint32_t raised = domain.interrupts().fetch_and(~kLineEnd) & kLineEnd;
    if (raised == 0)
        return kNoLineEnd;
    // The code was stored before the bit was raised (requestDomainExit,
    // ReplSession::interrupt), so it is visible once the bit is.
    return domain.exitCode.exchange(0, std::memory_order_acq_rel);
}

void VM::unwindSessionLine(Thread& t)
{
    // Non-RT, under the caller's mutator cover, with the session's thread not
    // executing (the driver handed the line over, or the synchronous
    // evaluation returned) -- and bound as this thread's VM::thread, which
    // resetStack() works on.
    assert(thread.get() == &t);

    // A stop over the session goes first.  Its members' frames are what a
    // debugger inspects, a member parked in it must be let go, and a line
    // paused at a breakpoint could otherwise never be interrupted.  The
    // execution's exit path: it releases the park, not the host's hold (a
    // hold still in force makes the next line start paused).
    if (stopCoordinator_) {
        if (stopCoordinator_->stopFormingOrActive())
            stopCoordinator_->endExecution();
        stopCoordinator_->cancelStepIfArmed(t);
    }
    t.debugSuppressChunk = nullptr;
    t.debugSuppressStmt = 0xffffffffu;
    t.debugSuppressActivation = 0;

    // Whatever the line was suspended in, it is not any more.
    t.threadSleep.store(false);
    t.awaitedFuture = Value::nilVal();
    t.pendingWaitFor = Value::nilVal();
    t.waitSuspension.clear();
    // Native continuations, deferred native/closure calls and conversions
    // all refer to frames that are about to go.
    t.nativeContinuationStack.clear();
    t.continuationCallbackReturned = false;
    t.nativeDefaultParamStack.clear();
    t.nativeParamConversionStack.clear();
    t.closureParamConversionStack.clear();
    t.pendingConversions.clear();
    t.conversionInProgress.clear();
    t.stmtActionStack.clear();
    // An event handler the line was running is abandoned with it; events
    // still queued stay queued for the next line (or the idle servicing).
    t.eventDispatch = Thread::EventDispatchState{};
    t.eventHandlerJustReturned = false;
    t.pendingUncaughtException = Value::nilVal();
    t.currentBoundCall = Value::nilVal();
    t.exceptionJumpPending.store(false, std::memory_order_relaxed);
    t.lastNativeCallRaised = false;
#ifdef ROXAL_COMPUTE_SERVER
    t.remoteComputeCallState.clear();
#endif
    // Frames and stack last.  resetStack() closes the upvalues still open
    // over the stack first, so a closure the line left behind keeps the
    // value it captured rather than reading a recycled slot.
    resetStack();
}

ExecutionStatus VM::activatePrepared(PreparedProgram program)
{
    if (!program.valid())
        return ExecutionStatus::CompileError;

    ScopedGCMutatorCover gcCover;
    const ExecutionRootValues& values = program.record_->roots.get();

    ptr<Thread> mainThread = Thread::create(defaultDomain_, ThreadKind::Main);
    threads.store(mainThread->id(), mainThread);
    thread = mainThread;

    // Preludes run now: the script thread exists, but the body's frame is not
    // pushed yet, so each prelude runs as its own self-contained top-level
    // frame -- returning cleanly when its frame pops the stack empty
    // (execute()'s execute_depth==1 && frames.empty() termination).  Any
    // `when` handler a prelude registers is therefore owned by THIS thread,
    // the one that will service the body.
    if (!values.preludes.empty()) {
        ExecutionStatus preludeStatus = ExecutionStatus::OK;
        for (const auto& prelude : values.preludes) {
            resetStack();
            auto [pstatus, presult] =
                invokeMethod(prelude.receiver, prelude.method, {});
            (void)presult;
            if (pstatus != ExecutionStatus::OK || hasRuntimeError()) {
                preludeStatus = ExecutionStatus::RuntimeError;
                break;
            }
        }
        if (preludeStatus != ExecutionStatus::OK) {
            // Undo the activation: the prelude may have started actors, and
            // the thread this call created is registered but will never run
            // a body.  And release the record HERE, under this frame's cover
            // -- see the note below the successful path.
            joinAllThreads();
            threads.erase(mainThread->id());
            thread.reset();
            program.reset();
            return preludeStatus;
        }
    }

    const Value closureValue = values.closure;
    resetStack();
    push(closureValue);
    const bool called = call(asClosure(closureValue), CallSpec(0));

    // Release the record HERE, while this frame's mutator cover is still
    // alive.  A by-value parameter is destroyed after the function's own
    // locals, so letting it fall out of scope would drop the launch's roots
    // -- unregistering them and then releasing their Values -- with no cover
    // in effect.  Native builds hide that behind conservative stack scanning;
    // wasm, which has no stack scanner, does not.
    program.reset();

    return called ? ExecutionStatus::OK : ExecutionStatus::RuntimeError;
}


std::size_t VM::abiInstanceSize()
{
    // Compiled inside libroxal with the library's feature flags, so this is
    // the authoritative sizeof(VM). Consumers compare against their own view.
    return sizeof(VM);
}



bool VM::hasMoreWork() const
{
    if (!thread) return false;
    if (thread->frames.empty()) return false;
    return true;
}

bool VM::isBlocked() const
{
    if (!thread) return false;
    return thread->threadSleep.load() || thread->awaitedFuture.isNonNil();
}

TimePoint VM::blockedUntil() const
{
    if (!thread) return TimePoint::max();
    if (thread->threadSleep.load()) return thread->threadSleepUntil.load();
    return TimePoint::max();  // future-blocked has no known deadline
}

// Throttle interval for the host-loop busy-pump (see dispatch loop). Kept well
// under one 60Hz frame (~16ms) so Roxal can monopolise the UI thread for at most
// this long before yielding to the host loop; pump() is cheap when idle, so this
// only exists to avoid a per-instruction syscall storm. Tunable.
static constexpr int64_t kHostPumpIntervalUs = 1000; // 1 ms

void VM::restartDataflowEngineIfStopped()
{
    if (!dataflowEngine || !dataflowEngineThread
        || dataflowEngine->runLoopActive())
        return;
    ActorInstance* inst = asActorInstance(dataflowEngineActor);
    CallSpec cs{}; cs.argCount = 0; cs.allPositional = true;
    Value callee { Value::boundNativeVal(dataflowEngineActor,
                       std::mem_fn(&VM::dataflow_run_native), true, nullptr, {}) };
    inst->queueCall(callee, cs, nullptr);
    dataflowEngineThread->wake();
}

ptr<Thread> VM::spawnActorThread(const Value& actorInstance, bool debugExcluded)
{
    ptr<Thread> t = Thread::create(domainForThisThread(), ThreadKind::Actor);
    if (debugExcluded)
        t->debugExcluded.store(true, std::memory_order_release);
    threads.store(t->id(), t);
    t->act(actorInstance);
    return t;
}

void VM::debugStopHostPump()
{
    if (hostEventLoop_)
        hostEventLoop_->waitForEvents(TimeDuration::milliSecs(4));
}

void VM::hostOrCondVarWait(Thread* thread, TimeDuration maxWait)
{
    // A REPL line blocked here (only the synchronous path ever blocks; a
    // driven one yields) must notice an interrupt that came from a signal
    // handler, which can raise the line's abort bit but not notify this
    // condvar.  So it never sleeps longer than this between looks.
    static constexpr int64_t kReplWaitSliceUs = 50000;   // 50 ms
    if (thread && thread->kind == ThreadKind::Repl
        && maxWait.microSecs() > kReplWaitSliceUs)
        maxWait = TimeDuration::microSecs(kReplWaitSliceUs);
    // Only the main thread may drive a host UI loop; actor threads (and any build
    // without a host loop installed) fall back to the plain sleep condvar.
    if (hostEventLoop_ && onMainThread()) {
        hostEventLoop_->waitForEvents(maxWait);
        return;
    }
    if (maxWait.microSecs() <= 0) return;
    std::unique_lock<std::mutex> lk(thread->sleepMutex);
    thread->sleepCondVar.wait_for(lk, std::chrono::microseconds(maxWait.microSecs()));
}

void VM::waitForFuture(const ptr<Thread>& thread, ObjFuture* fut, TimeDuration maxWait)
{
    fut->addWaiter(thread);
    if (hostEventLoop_ && onMainThread()) {
        hostOrCondVarWait(thread.get(), maxWait);
        return;
    }
    std::unique_lock<std::mutex> lk(thread->sleepMutex);
    if (fut->future.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
        thread->sleepCondVar.wait_for(lk, std::chrono::microseconds(maxWait.microSecs()));
}


ReplSessionState& VM::ensureReplSession()
{
    if (!replSession_)
        replSession_ = std::make_unique<ReplSessionState>();
    return *replSession_;
}

ReplSession VM::defaultReplSession()
{
    return ReplSession(*this, ensureReplSession());
}

ReplSession VM::createReplSession(ReplOptions options)
{
    // Version 1 has one session per VM.  The handle is already per-session,
    // so additional sessions are an implementation change rather than an API
    // change for callers.
    (void)options;
    return defaultReplSession();
}

void VM::configureFragmentCompiler(RoxalCompiler& compiler, bool replMode)
{
    compiler.setOutputBytecodeDisassembly(outputBytecodeDisassembly);
    compiler.setCacheReadEnabled(cacheReadsEnabled());
    compiler.setCacheWriteEnabled(cacheWritesEnabled());
    compiler.setModulePaths(modulePaths);
    compiler.setReplMode(replMode);
    compiler.setModuleResolverVM(this);
}

ExecutionStatus VM::evaluateFragmentOnThisThread(ReplSessionState& session,
                                                 PreparedProgram fragment)
{
    if (!fragment.valid()) {
        session.fragmentInFlight.store(false, std::memory_order_release);
        return ExecutionStatus::CompileError;
    }
    // The claim is this execution's from here; released explicitly below.
    fragment.record_->fragmentClaimHeld = false;

    ScopedGCMutatorCover gcCover;

    // The session's thread outlives each fragment: handlers and actors an
    // earlier fragment registered belong to it, and must still be serviced by
    // the thread running this one.  Its domain likewise: a fragment's errors
    // and exits are the session's, not the next program run's.
    if (!session.thread) {
        session.ensureDomain();
        session.thread = Thread::create(session.domain, ThreadKind::Repl);
        replThread = session.thread;
    }
    thread = session.thread;
    // Cleared AFTER binding the thread: the flag is the session domain's,
    // and clearing before would have cleared the caller's domain instead.
    clearRuntimeErrorFlag();
    // A line abort that landed while no line ran belonged to no line.
    session.domain->interrupts().fetch_and(~uint32_t(ExecutionDomain::IntrLineAbort));
    if (stopCoordinator_)
        stopCoordinator_->beginExecution();
    markMainThread();
    resetStack();

    const Value closureValue = fragment.record()->roots.get().closure;
    // From here an interrupt() or exit() reaches this line (and only while
    // it runs: one that loses the race with its end is dropped by the next).
    session.domain->lineRunning.store(true, std::memory_order_release);
    auto resultPair = invokeClosure(asClosure(closureValue), {});
    session.domain->lineRunning.store(false, std::memory_order_release);

    ExecutionStatus result = resultPair.first;
    if (hasRuntimeError())
        result = ExecutionStatus::RuntimeError;

    // A line ended early -- interrupted, or (on this path, a process exit)
    // exit() typed in it -- returned from the exit guard with its frames
    // still on the session's thread.  Take the bits so the next line does
    // not die on its first instruction, and put the thread back to idle.
    // A failed line is unwound the same way: runtimeError() reset its stack
    // but not what it was suspended in.
    const bool ended = takeLineEnd(*session.domain) != kNoLineEnd;
    if (ended || result == ExecutionStatus::RuntimeError)
        unwindSessionLine(*thread);
    if (ended && result != ExecutionStatus::RuntimeError)
        result = ExecutionStatus::OK;
    if (result == ExecutionStatus::OK)
        session.roots.get().lastResult = ended ? Value::nilVal() : resultPair.second;

    // Released while covered, before the fragment handle goes away.
    fragment.reset();
    session.fragmentInFlight.store(false, std::memory_order_release);
    thread.reset();
    return result;
}



ObjModuleType* VM::replModuleType() const
{
    if (!replSession_)
        return nullptr;
    const Value& module = replSession_->roots.get().module;
    if (module.isNil())
        return nullptr;
    return asModuleType(module);
}

ObjModuleType* VM::ensureReplModule()
{
    ReplSessionState& session = ensureReplSession();
    if (session.roots.get().module.isNil()) {
        // The compiler normally mints the session's module on its first
        // fragment.  An embedding that needs to pre-populate session globals
        // before any input arrives creates it up front instead; later
        // compiles find it already there and reuse it.
        ScopedGCMutatorCover gcCover;
        auto modUP = newModuleTypeObj(toUnicodeString("cli"));
        session.roots.get().module = Value::objVal(std::move(modUP));
    }
    return asModuleType(session.roots.get().module);
}

void VM::importModuleVarsInto(ObjModuleType* target,
                              const std::vector<Value>& sources)
{
    if (target == nullptr)
        throw std::runtime_error("VM::importModuleVarsInto: target is null");

    // Match OpCode::ImportModuleVars wildcard branch semantics.  Overwrite
    // when target is the session's module (so re-imports refresh stale
    // bindings) and clone OverloadSets so a later local FuncDecl can replace
    // them.
    const bool replReimport = (replModuleType() == target);

    auto storeImported = [&](int32_t hash, const ustring& name,
                             const Value& v) {
        if (v.isObj() && isOverloadSet(v)) {
            auto cloneObj = newOverloadSetObj(name);
            auto* src = asOverloadSet(v);
            cloneObj->closures = src->closures;
            cloneObj->importedFromModule = true;
            target->vars.store(hash, name,
                               Value::objRef(cloneObj.release()),
                               /*overwrite=*/replReimport);
        } else {
            target->vars.store(hash, name, v, /*overwrite=*/replReimport);
        }
    };

    for (const Value& srcVal : sources) {
        if (!isModuleType(srcVal))
            throw std::runtime_error(
                "VM::importModuleVarsInto: source is not a module type");
        auto* srcModule = asModuleType(srcVal);
        srcModule->vars.forEach(
            [&](const VariablesMap::NameValue& nv) {
                storeImported(nv.first.hashCode(), nv.first, nv.second);
            });
    }
}

thread_local ptr<Thread> VM::thread;

bool VM::call(ObjClosure* closure, const CallSpec& callSpec)
{
    // A function declared @builtin only reaches here when its native
    // implementation was never linked (module disabled in this build, or a
    // stale compiled module cache) — running the empty stub body would
    // silently return nil, so fail loudly instead.
    ObjFunction* stubCheckFn = asFunction(closure->function);
    if (!stubCheckFn->annotations.empty() && !stubCheckFn->builtinInfo) [[unlikely]] {
        for (const auto& annot : stubCheckFn->annotations) {
            if (annot && annot->name == "builtin") {
                std::string modName;
                if (stubCheckFn->moduleType.isNonNil())
                    modName = toUTF8StdString(asModuleType(stubCheckFn->moduleType)->name);
                runtimeError("'" + toUTF8StdString(stubCheckFn->name) +
                             "' is declared @builtin but has no native implementation" +
                             (modName.empty() ? std::string{}
                                              : " — the '" + modName + "' module is disabled in this build, "
                                                "or its compiled module cache is stale (delete modules/." +
                                                modName + ".roc or run with --recompile)"));
                return false;
            }
        }
    }

    // closure,frame pair for any param default value 'func' calls
    std::vector<std::pair<Value,CallFrame>> defValFrames {};

    // Check if function has variadic parameter
    assert(asFunction(closure->function)->funcType.has_value());
    ptr<type::Type> calleeType { asFunction(closure->function)->funcType.value() };
    bool hasVariadic = calleeType->func.has_value() && calleeType->func.value().hasVariadic();
    size_t regularArity = asFunction(closure->function)->arity;

    // fast-path: if callee supplied all arguments by position and none are missing,
    //  nothing special to do (but not for variadic functions which need arg collection)
    bool paramDefaultAndArgsReorderNeeded = hasVariadic || !(callSpec.allPositional && callSpec.argCount == regularArity);

    CallFrame callframe {};
    auto argCount = callSpec.argCount;

    if (paramDefaultAndArgsReorderNeeded) {

        callframe.reorderArgs = callSpec.paramPositions(calleeType, true);

        // Handle variadic args: collect extra args into a list
        Value variadicList = Value::nilVal();
        size_t variadicArgCount = 0;
        // Count regular params that actually have args assigned (vs using defaults)
        // This is needed because named args can leave gaps in regular params
        size_t regularArgsAssigned = 0;
        for (size_t i = 0; i < regularArity && i < callframe.reorderArgs.size(); i++) {
            if (callframe.reorderArgs[i] >= 0) {
                regularArgsAssigned++;
            }
        }
        if (hasVariadic && argCount > regularArgsAssigned) {
            variadicArgCount = argCount - regularArgsAssigned;
            // Create list and collect variadic args from stack
            variadicList = Value::listVal();
            ObjList* list = asList(variadicList);

            // Args are on stack: [callee][arg0][arg1]...[argN-1] <- stackTop
            // Variadic args are the last variadicArgCount args
            Value* variadicStart = &(*(thread->stackTop - variadicArgCount));
            for (size_t i = 0; i < variadicArgCount; i++) {
                list->append(variadicStart[i]);
            }

            // Pop variadic args from stack (they're now in the list)
            for (size_t i = 0; i < variadicArgCount; i++) {
                pop();
            }
            argCount = regularArgsAssigned;  // Now only regular args remain
        }

        // handle execution of default param expression 'func' for params not supplied
        // For variadic functions, we need to enter this block even if regular args are satisfied
        // because we still need to handle the variadic param (either empty list or collected args)
        if (argCount < regularArity || hasVariadic) {
            auto paramTypes { calleeType->func.value().params };
            // for each missing arg
            for(int16_t paramIndex = 0; paramIndex < callframe.reorderArgs.size(); paramIndex++) {
                if (callframe.reorderArgs[paramIndex] == -1) { // -1 -> not supplied in callSpec

                    // lookup param name hash
                    auto param { paramTypes.at(paramIndex) };
                    #ifdef DEBUG_BUILD
                    assert(param.has_value());
                    #endif

                    // For variadic param, create empty list (no default func lookup)
                    if (param.value().variadic) {
                        push(Value::listVal());
                        callframe.reorderArgs[paramIndex] = argCount;
                        argCount++;
                        continue;
                    }

                    auto funcIt = asFunction(closure->function)->paramDefaultFunc.find(param.value().nameHashCode);
                    #ifdef DEBUG_BUILD
                    if (funcIt == asFunction(closure->function)->paramDefaultFunc.cend())
                        runtimeError("No default value function found for parameter '"+toUTF8StdString(param.value().name)+"' in function '"+toUTF8StdString(asFunction(closure->function)->name)+"'.");
                    assert(funcIt != asFunction(closure->function)->paramDefaultFunc.cend());
                    #endif

                    Value defValFunc = funcIt->second; // ObjFunction

                    // call it, which will leave the returned default val on the stack as an arg for this call
                    Value defValClosure = Value::closureVal(defValFunc); //  ObjClosure

                    // normal after emit Op Closure in compiler
                    // for (int i = 0; i < function->upvalueCount; i++) {
                    //         emitByte(functionScope.upvalues[i].isLocal ? 1 : 0);
                    //         emitByte(functionScope.upvalues[i].index);
                    //     }

                    // normal on exec Closure Op in VM
                    // for (int i = 0; i < closure->upvalues.size(); i++) {
                    //     uint8_t isLocal = readByte();
                    //     uint8_t index = readByte();
                    //     ObjUpvalue* upvalue;
                    //     if (isLocal)
                    //         upvalue = captureUpvalue(*(frame->slots + index));
                    //     else
                    //         upvalue = frame->closure->upvalues[index];
                    //     upvalue->incRef();
                    //     closure->upvalues[i] = upvalue;
                    // }

                    if (asClosure(defValClosure)->upvalues.size() > 0) {
                        auto paramName = param.value().name;
                        runtimeError("Captured variables in default parameter '"+toUTF8StdString(paramName)+"' value expressions are not allowed"
                                    +" in declaration of function '"+toUTF8StdString(asFunction(closure->function)->name)+"'.");
                        return false;
                    }

                    call(asClosure(defValClosure),CallSpec(0));
                    defValFrames.push_back(std::make_pair(defValClosure ,*(thread->frames.end()-1)) );
                    thread->popFrame();

                    // push a place-holder (nil) value onto the stack for the value
                    //  (since caller didn't push it before the call)
                    push(Value::nilVal());

                    // record ...


                    // now add the map from param index to arg where it will be on the stack
                    //  once the default value func returns
                    callframe.reorderArgs[paramIndex] = argCount;
                    argCount++;

                }
                else if (callframe.reorderArgs[paramIndex] == -2) {
                    // -2 indicates variadic param with args to collect
                    // The variadic list was already created and args collected above
                    // Push the list and record its position
                    push(variadicList);
                    callframe.reorderArgs[paramIndex] = argCount;
                    argCount++;
                }
            }

            // if the final arg ordering matches parameter ordering (i.e. in-order)
            //  then no need to reorder stack later
            bool argsInOrder = true;
            for(int16_t i=0; i<callframe.reorderArgs.size();i++)
                if (callframe.reorderArgs[i] != i) {
                    argsInOrder=false;
                    break;
                }
            if (argsInOrder)
                callframe.reorderArgs.clear();
        }
        else if (argCount > regularArity && !hasVariadic) {
            runtimeError("Passed "+std::to_string(argCount)+" arguments for function "
                        +toUTF8StdString(asFunction(closure->function)->name)+" which has "
                        +std::to_string(regularArity)+" parameters.");
            return false;
        }

        // Verify final arg count
        if (hasVariadic) {
            assert(argCount == calleeType->func.value().params.size());
        }
        else {
            assert(argCount == regularArity);
        }
    }

    if (thread->frames.size() > callFrameLimit) {
        reportStackOverflow();
        return false;
    }


    callframe.closure = Value::objRef(closure);
    callframe.startIp = callframe.ip = asFunction(closure->function)->chunk->code.begin();
    callframe.slots = &(*(thread->stackTop - argCount - 1));
    callframe.strict = asFunction(closure->function)->strict;
    callframe.callerStrict = !thread->frames.empty() && (thread->frames.end()-1)->strict;
    thread->pushFrame(callframe);
    thread->frameStart = true;

    // the closures for default arg values must be executed before this closure call, so put
    //  them above it on the frame stack
    // NB: although these default value call frames are all stacked one upon another, they
    //     logically have the main callframe as their parent (so we set it as such)
    auto numDefaultValueFrames = defValFrames.size();
    if (numDefaultValueFrames>0) {
        CallFrames::iterator parentCallFrame = thread->frames.end()-1;
        for(auto fi = defValFrames.rbegin(); fi != defValFrames.rend(); fi++) {
            auto& closureFrame { *fi };
            push(closureFrame.first); // push closure value for def val func
            auto& frame { closureFrame.second };
            frame.parent = parentCallFrame;
            frame.slots = &(*(thread->stackTop - 1));
            thread->pushFrame(frame);
            // reset parent
            (thread->frames.end()-1)->parent = parentCallFrame;

            thread->frameStart = true;
            numDefaultValueFrames--;
        }

        if (thread->frames.size() > callFrameLimit) {
            reportStackOverflow();
            return false;
        }
    }



    return true;
}



bool VM::call(ValueType builtinType, const CallSpec& callSpec)
{
    auto argBegin = thread->stackTop - callSpec.argCount;
    auto argEnd = thread->stackTop;
    try {
        // Orient constructor with named parameters
        if (builtinType == ValueType::Orient && callSpec.argCount > 0) {
            static const uint16_t rpyHash   = toUnicodeString("rpy").hashCode() & 0x7fff;
            static const uint16_t rHash     = toUnicodeString("r").hashCode() & 0x7fff;
            static const uint16_t pHash     = toUnicodeString("p").hashCode() & 0x7fff;
            static const uint16_t yHash     = toUnicodeString("y").hashCode() & 0x7fff;
            static const uint16_t eulerHash = toUnicodeString("euler").hashCode() & 0x7fff;
            static const uint16_t axesHash  = toUnicodeString("axes").hashCode() & 0x7fff;
            static const uint16_t quatHash  = toUnicodeString("quat").hashCode() & 0x7fff;
            static const uint16_t matHash   = toUnicodeString("mat").hashCode() & 0x7fff;
            static const uint16_t axisHash  = toUnicodeString("axis").hashCode() & 0x7fff;
            static const uint16_t angleHash = toUnicodeString("angle").hashCode() & 0x7fff;

            Value vRpy, vR, vP, vY, vEuler, vAxes, vQuat, vMat, vAxis, vAngle;

            for (size_t i = 0; i < callSpec.argCount; ++i) {
                Value arg = *(argBegin + i);
                bool isNamed = !callSpec.allPositional && !callSpec.args[i].positional;
                if (!isNamed)
                    throw std::runtime_error("orient constructor requires named parameters (e.g. orient(r=0deg, p=45deg, y=0deg))");

                uint16_t hash = callSpec.args[i].paramNameHash & 0x7fff;
                if      (hash == rpyHash)   vRpy = arg;
                else if (hash == rHash)     vR = arg;
                else if (hash == pHash)     vP = arg;
                else if (hash == yHash)     vY = arg;
                else if (hash == eulerHash) vEuler = arg;
                else if (hash == axesHash)  vAxes = arg;
                else if (hash == quatHash)  vQuat = arg;
                else if (hash == matHash)   vMat = arg;
                else if (hash == axisHash)  vAxis = arg;
                else if (hash == angleHash) vAngle = arg;
                else throw std::runtime_error("orient constructor: unknown parameter");
            }

            Eigen::Quaterniond q = Eigen::Quaterniond::Identity();
            int groups = 0;

            // Group: r=, p=, y=
            if (!vR.isNil() || !vP.isNil() || !vY.isNil()) {
                if (vR.isNil() || vP.isNil() || vY.isNil())
                    throw std::runtime_error("orient: r=, p=, y= must all be specified together");
                double roll  = extractAngleRadians(vR);
                double pitch = extractAngleRadians(vP);
                double yaw   = extractAngleRadians(vY);
                q = Eigen::AngleAxisd(yaw, Eigen::Vector3d::UnitZ())
                  * Eigen::AngleAxisd(pitch, Eigen::Vector3d::UnitY())
                  * Eigen::AngleAxisd(roll, Eigen::Vector3d::UnitX());
                groups++;
            }

            // Group: rpy=
            if (!vRpy.isNil()) {
                auto angles = extractAngleVector3(vRpy);
                q = Eigen::AngleAxisd(angles[2], Eigen::Vector3d::UnitZ())
                  * Eigen::AngleAxisd(angles[1], Eigen::Vector3d::UnitY())
                  * Eigen::AngleAxisd(angles[0], Eigen::Vector3d::UnitX());
                groups++;
            }

            // Group: euler= + axes=
            if (!vEuler.isNil()) {
                if (vAxes.isNil())
                    throw std::runtime_error("orient: euler= requires axes= (e.g. axes=\"ZXZ\")");
                if (!isString(vAxes))
                    throw std::runtime_error("orient: axes= must be a string (e.g. \"ZXZ\")");
                auto axes = parseEulerAxes(toUTF8StdString(asStringObj(vAxes)->s));
                auto angles = extractAngleVector3(vEuler);
                q = Eigen::AngleAxisd(angles[0], axisVector(axes[0]))
                  * Eigen::AngleAxisd(angles[1], axisVector(axes[1]))
                  * Eigen::AngleAxisd(angles[2], axisVector(axes[2]));
                groups++;
            }

            // Group: quat=
            if (!vQuat.isNil()) {
                if (!isVector(vQuat) || asVector(vQuat)->length() != 4)
                    throw std::runtime_error("orient: quat= must be a vector of 4 elements [x y z w]");
                auto* vec = asVector(vQuat);
                q = Eigen::Quaterniond(vec->vec()[3], vec->vec()[0], vec->vec()[1], vec->vec()[2]); // w,x,y,z
                q.normalize();
                groups++;
            }

            // Group: mat=
            if (!vMat.isNil()) {
                if (!isMatrix(vMat))
                    throw std::runtime_error("orient: mat= must be a 3x3 rotation matrix");
                auto* mat = asMatrix(vMat);
                if (mat->rows() != 3 || mat->cols() != 3)
                    throw std::runtime_error("orient: mat= must be a 3x3 rotation matrix");
                Eigen::Matrix3d m;
                for (int r = 0; r < 3; ++r)
                    for (int c = 0; c < 3; ++c)
                        m(r,c) = mat->mat()(r,c);
                q = Eigen::Quaterniond(m);
                q.normalize();
                groups++;
            }

            // Group: axis= + angle=
            if (!vAxis.isNil() || !vAngle.isNil()) {
                if (vAxis.isNil() || vAngle.isNil())
                    throw std::runtime_error("orient: axis= and angle= must be specified together");
                Eigen::Vector3d axis;
                if (isVector(vAxis)) {
                    if (asVector(vAxis)->length() != 3)
                        throw std::runtime_error("orient: axis= must be a 3D vector");
                    axis = Eigen::Vector3d(asVector(vAxis)->vec()[0], asVector(vAxis)->vec()[1], asVector(vAxis)->vec()[2]);
                } else if (isList(vAxis)) {
                    auto* lst = asList(vAxis);
                    if (lst->length() != 3)
                        throw std::runtime_error("orient: axis= must have 3 elements");
                    // Extract values — could be quantities (lengths) or bare reals
                    std::array<int32_t,4> dims = {0,0,0,0};
                    bool isDimensioned = false;
                    for (int i = 0; i < 3; ++i) {
                        double siVal;
                        if (!tryExtractQuantity(lst->getElement(i), siVal, dims, isDimensioned)) {
                            if (lst->getElement(i).isNumber())
                                siVal = lst->getElement(i).isReal() ? lst->getElement(i).asReal() : static_cast<double>(lst->getElement(i).asInt());
                            else
                                throw std::runtime_error("orient: axis= list elements must be numbers or quantities");
                        }
                        axis[i] = siVal;
                    }
                } else {
                    throw std::runtime_error("orient: axis= must be a vector or list");
                }
                axis.normalize();
                double angle = extractAngleRadians(vAngle);
                q = Eigen::Quaterniond(Eigen::AngleAxisd(angle, axis));
                groups++;
            }

            if (groups > 1)
                throw std::runtime_error("orient constructor: specify only one parameter group (rpy, r/p/y, euler+axes, quat, mat, or axis+angle)");

            // Handle stray axes= without euler=
            if (!vAxes.isNil() && vEuler.isNil())
                throw std::runtime_error("orient: axes= requires euler=");

            *(thread->stackTop - callSpec.argCount - 1) = Value::orientVal(q);
            popN(callSpec.argCount);
            return true;
        }

        // Special handling for tensor - supports varargs ints + named params
        if (builtinType == ValueType::Tensor && callSpec.argCount > 0) {
            // Hash codes for named param lookup
            static const uint16_t dtypeHash = toUnicodeString("dtype").hashCode() & 0x7fff;
            static const uint16_t dataHash = toUnicodeString("data").hashCode() & 0x7fff;
            static const uint16_t shapeHash = toUnicodeString("shape").hashCode() & 0x7fff;
            static const uint16_t bytesHash = toUnicodeString("bytes").hashCode() & 0x7fff;

            std::vector<int64_t> shape;
            std::vector<double> data;
            TensorDType dtype = TensorDType::Float64;
            bool hasData = false;
            Value bytesArg = Value::nilVal();  // raw-bytes reinterpret source (bytes=)
            bool hasBytes = false;

            // Process all arguments
            for (size_t i = 0; i < callSpec.argCount; ++i) {
                Value arg = *(argBegin + i);
                bool isNamed = !callSpec.allPositional && !callSpec.args[i].positional;

                if (isNamed) {
                    uint16_t hash = callSpec.args[i].paramNameHash & 0x7fff;
                    if (hash == dtypeHash) {
                        if (isString(arg))
                            dtype = tensorDTypeFromString(toUTF8StdString(asStringObj(arg)->s));
                        else
                            throw std::runtime_error("tensor dtype must be a string");
                    } else if (hash == dataHash) {
                        if (isList(arg)) {
                            auto dataList = asList(arg)->getElements();
                            data.reserve(dataList.size());
                            for (const auto& v : dataList) {
                                if (!v.isNumber())
                                    throw std::runtime_error("tensor data elements must be numeric");
                                data.push_back(v.isInt() ? static_cast<double>(v.asInt()) : v.asReal());
                            }
                            hasData = true;
                        } else {
                            throw std::runtime_error("tensor data must be a list");
                        }
                    } else if (hash == shapeHash) {
                        if (isList(arg)) {
                            auto shapeList = asList(arg)->getElements();
                            shape.reserve(shapeList.size());
                            for (const auto& v : shapeList) {
                                if (!v.isInt())
                                    throw std::runtime_error("tensor shape elements must be integers");
                                shape.push_back(v.asInt());
                            }
                        } else {
                            throw std::runtime_error("tensor shape must be a list");
                        }
                    } else if (hash == bytesHash) {
                        if (!isList(arg))
                            throw std::runtime_error("tensor bytes must be a list of bytes");
                        bytesArg = arg;
                        hasBytes = true;
                    }
                    // Ignore unknown named params (or could throw)
                } else {
                    // Positional argument
                    if (arg.isInt()) {
                        // Int -> shape dimension
                        shape.push_back(arg.asInt());
                    } else if (isList(arg) && shape.empty()) {
                        // First positional list -> shape list
                        auto shapeList = asList(arg)->getElements();
                        shape.reserve(shapeList.size());
                        for (const auto& v : shapeList) {
                            if (!v.isInt())
                                throw std::runtime_error("tensor shape elements must be integers");
                            shape.push_back(v.asInt());
                        }
                    } else if (isList(arg)) {
                        // Subsequent list -> data (backward compat)
                        auto dataList = asList(arg)->getElements();
                        data.reserve(dataList.size());
                        for (const auto& v : dataList) {
                            if (!v.isNumber())
                                throw std::runtime_error("tensor data elements must be numeric");
                            data.push_back(v.isInt() ? static_cast<double>(v.asInt()) : v.asReal());
                        }
                        hasData = true;
                    } else if (isString(arg)) {
                        // Positional string -> dtype (backward compat)
                        dtype = tensorDTypeFromString(toUTF8StdString(asStringObj(arg)->s));
                    } else if (isTensor(arg) && shape.empty()) {
                        // Copy constructor
                        *(thread->stackTop - callSpec.argCount - 1) = Value(asTensor(arg)->clone(nullptr));
                        popN(callSpec.argCount);
                        return true;
                    } else if (isVector(arg) && shape.empty()) {
                        // tensor(vector) → 1D tensor
                        auto vec = asVector(arg);
                        std::vector<int64_t> vecShape = { static_cast<int64_t>(vec->length()) };
                        std::vector<double> vecData(vec->vec().data(), vec->vec().data() + vec->length());
                        *(thread->stackTop - callSpec.argCount - 1) = Value::tensorVal(vecShape, vecData, TensorDType::Float64);
                        popN(callSpec.argCount);
                        return true;
                    } else if (isMatrix(arg) && shape.empty()) {
                        // tensor(matrix) → 2D tensor
                        auto mat = asMatrix(arg);
                        int64_t rows = mat->mat().rows();
                        int64_t cols = mat->mat().cols();
                        std::vector<int64_t> matShape = { rows, cols };
                        std::vector<double> matData;
                        matData.reserve(rows * cols);
                        for (int64_t r = 0; r < rows; ++r)
                            for (int64_t c = 0; c < cols; ++c)
                                matData.push_back(mat->mat()(r, c));
                        *(thread->stackTop - callSpec.argCount - 1) = Value::tensorVal(matShape, matData, TensorDType::Float64);
                        popN(callSpec.argCount);
                        return true;
                    } else {
                        throw std::runtime_error("tensor constructor: unexpected argument type");
                    }
                }
            }

            if (shape.empty())
                throw std::runtime_error("tensor constructor requires shape");

            if (hasBytes) {
                if (hasData)
                    throw std::runtime_error("tensor: specify data= or bytes=, not both");
                // Validate against dtype after the whole arg list is processed
                // (named args can arrive in any order).
                int64_t numel = 1;
                for (auto s : shape) numel *= s;
                size_t need = static_cast<size_t>(numel) * tensorDTypeSize(dtype);
                ObjList* bl = asList(bytesArg);

                // Zero-copy steal when the source is a sole-owner packed byte
                // list (e.g. move(blob) or a temporary): non-ORT adopts the
                // buffer, ORT still memcpies. Otherwise copy from a byte view.
                bool soleOwner = bytesArg.isObj() && !bytesArg.isConst()
                              && bytesArg.asObj()->control->snapshotToken == nullptr
                              && bytesArg.asObj()->control->strong.load(std::memory_order_relaxed) == 1;
                Value result;
                if (bl->isPackedBytes() && soleOwner) {
                    std::vector<uint8_t> moved = bl->stealPackedBytes();
                    if (moved.size() != need)
                        throw std::runtime_error("tensor bytes= length " + std::to_string(moved.size())
                                                 + " does not match shape/dtype (" + std::to_string(need) + ")");
                    result = Value::objVal(newTensorObj(shape, dtype, std::move(moved)));
                } else if (const std::vector<uint8_t>* pb = bl->packedBytes()) {
                    if (pb->size() != need)
                        throw std::runtime_error("tensor bytes= length " + std::to_string(pb->size())
                                                 + " does not match shape/dtype (" + std::to_string(need) + ")");
                    result = Value::objVal(newTensorObj(shape, dtype, pb->data(), pb->size()));
                } else {
                    // Boxed list: gather bytes (byte or int 0..255), then copy.
                    std::vector<uint8_t> tmp;
                    tmp.reserve(static_cast<size_t>(bl->length()));
                    for (int32_t i = 0; i < bl->length(); ++i) {
                        Value v = bl->getElement(i);
                        if (v.isByte()) tmp.push_back(v.asByte());
                        else if (v.isInt()) {
                            int iv = v.asInt();
                            if (iv < 0 || iv > 255)
                                throw std::runtime_error("tensor bytes= element out of byte range");
                            tmp.push_back(static_cast<uint8_t>(iv));
                        } else {
                            throw std::runtime_error("tensor bytes= expects a list of bytes");
                        }
                    }
                    if (tmp.size() != need)
                        throw std::runtime_error("tensor bytes= length " + std::to_string(tmp.size())
                                                 + " does not match shape/dtype (" + std::to_string(need) + ")");
                    result = Value::objVal(newTensorObj(shape, dtype, tmp.data(), tmp.size()));
                }
                *(thread->stackTop - callSpec.argCount - 1) = result;
                popN(callSpec.argCount);
                return true;
            }

            Value result = hasData
                ? Value::tensorVal(shape, data, dtype)
                : Value::tensorVal(shape, dtype);
            *(thread->stackTop - callSpec.argCount - 1) = result;
            popN(callSpec.argCount);
            return true;
        }

        if (!callSpec.allPositional) {
            auto ctorType = builtinConstructorType(builtinType);
            if (!ctorType)
                throw std::runtime_error("Named parameters unsupported in constructor for " + to_string(builtinType));
            auto paramPositions = callSpec.paramPositions(ctorType, true);
            std::vector<Value> ordered;
            ordered.reserve(paramPositions.size());
            for (size_t pi = 0; pi < paramPositions.size(); ++pi) {
                int pos = paramPositions[pi];
                if (pos >= 0)
                    ordered.push_back(*(argBegin + pos));
                else
                    ordered.push_back(Value::nilVal());
            }
            *(thread->stackTop - callSpec.argCount - 1) = construct(builtinType, ordered.begin(), ordered.end());
            popN(callSpec.argCount);
            return true;
        }

        // Check for user-defined conversion operator as fallback before construct()
        if (callSpec.argCount == 1 && (isObjectInstance(*argBegin) || isActorInstance(*argBegin))) {
            Value arg = *argBegin;
            // Remove callee+arg from stack; tryConvertValue manages stack for async
            popN(callSpec.argCount + 1);
            auto outcome = tryConvertValue(arg, Value::typeVal(builtinType), false, /*implicitCall=*/false,
                                           Thread::PendingConversion::Kind::TypeConversion);
            if (outcome.result == ConversionResult::NeedsAsyncFrame)
                return true;
            if (outcome.result == ConversionResult::ConvertedSync) {
                push(outcome.convertedValue);
                return true;
            }
            // No conversion operator — restore stack and fall through to construct()
            push(Value::typeVal(builtinType)); // callee placeholder
            push(arg);
            argBegin = thread->stackTop - 1;
            argEnd = thread->stackTop;
        }

        Value constructed = construct(builtinType, argBegin, argEnd);
        if (isSignal(constructed) && asSignal(constructed)->signal &&
            !asSignal(constructed)->signal->hasSrcOrigin()) {
            auto loc = currentSourceLocation();
            asSignal(constructed)->signal->setSrcOrigin(loc.name, loc.line, loc.col);
        }
        *(thread->stackTop - callSpec.argCount - 1) = constructed;
        popN(callSpec.argCount);
        return true;
    } catch (std::exception& e) {
        runtimeError(e.what());
    }
    return false;
}


bool VM::callValue(const Value& callee, const CallSpec& callSpec)
{

    // Only a closure call can be lifted into a dataflow node, so establish
    // that before scanning the arguments: isSignal() dereferences the object
    // header of every object-valued argument, and a native call, a type
    // constructor or a bound-method dispatch would pay for a result it cannot
    // use.  signalArg therefore implies a closure callee on its own.
    bool signalArg = false;
    if (callee.isObj() && objType(callee) == ObjType::Closure) {
        for(int i=0;i<callSpec.argCount;i++)
            if (isSignal(peek(i))) { signalArg = true; break; }
    }

    if (signalArg) {
        Value closureVal = callee;
        std::vector<ptr<df::Signal>> sigArgs;
        df::FuncNode::ConstArgMap constArgs;
        bool lift = true;  // untyped closures keep today's lift behavior

        auto functionObj = asFunction(asClosure(closureVal)->function);

        // @nolift: this function consumes signals ITSELF, so a call to it must
        // never become a node.  wait(for=sig) is the case that needs it -- its
        // 'for' parameter deliberately takes an unresolved awaitable (a future,
        // an event or a signal), so it can be neither a value parameter (which
        // would lift) nor ':signal' (which would reject the other two).
        // Guarded like the @builtin stub check in VM::call: an ordinary
        // function carries no annotations, so this costs one empty test.  The
        // scan itself is already cold -- we only reach it when a call has a
        // signal argument, and the lift it precedes allocates a FuncNode and
        // takes the engine mutex.  If @nolift ever spreads beyond wait(), the
        // precedent for making it free is ObjFunction::builtinInfo: an
        // annotation-derived field computed once at link time.
        bool noLift = false;
        if (!functionObj->annotations.empty()) [[unlikely]] {
            for (const auto& annot : functionObj->annotations) {
                if (annot && annot->name == "nolift") {
                    noLift = true;
                    break;
                }
            }
        }

        if (noLift) {
            lift = false;
        } else if (functionObj->funcType.has_value()) {
            auto calleeType = functionObj->funcType.value();
            auto paramPositions = callSpec.paramPositions(calleeType, true);
            const auto& funcType = calleeType->func.value();

            auto paramIsSignal = [&](size_t pi) {
                const auto& p = funcType.params[pi];
                return p.has_value() && p->type.has_value()
                    && p->type.value()->builtin == type::BuiltinType::Signal;
            };

            // Classification: a signal arg landing on a param declared
            // ':signal' passes through as a first-class value (wiring func);
            // one landing on a value-typed (or untyped) param lifts the call
            // into a dataflow node.
            bool signalOnValueParam = false;
            bool signalOnSignalParam = false;
            std::vector<bool> argClaimed(size_t(callSpec.argCount), false);
            for (size_t pi = 0; pi < paramPositions.size(); ++pi) {
                int argIndex = paramPositions[pi];
                if (argIndex < 0) continue;  // -1 defaulted, -2 variadic
                argClaimed[size_t(argIndex)] = true;
                if (isSignal(peek(callSpec.argCount - 1 - argIndex))) {
                    if (paramIsSignal(pi))
                        signalOnSignalParam = true;
                    else
                        signalOnValueParam = true;
                }
            }
            // Args not claimed by a named param were absorbed by a variadic
            // param — a signal there can be neither an input port nor a
            // wiring constant.  Checked unconditionally: a call whose ONLY
            // signal argument lands in the variadic sets neither flag above,
            // and would otherwise slip through and hand the callee a raw
            // signal.
            for (int ai = 0; ai < callSpec.argCount; ++ai) {
                if (!argClaimed[size_t(ai)] && isSignal(peek(callSpec.argCount - 1 - ai))) {
                    runtimeError("signal arguments cannot be passed to a variadic parameter");
                    return false;
                }
            }

            if (funcType.isProc) {
                // A proc yields no value, so a node built from one would have
                // no output -- there is nothing for the network to carry.  A
                // proc is an action performed NOW, so its signal arguments are
                // sampled by the ordinary parameter conversion instead (this
                // is what makes print(sig) print the current value rather than
                // build a node that prints on every tick).
                lift = false;
            } else if (!signalOnValueParam) {
                // Pure wiring call: the func receives the signals themselves
                // and runs once (its interior calls may lift sub-nodes).
                lift = false;
            } else if (signalOnSignalParam) {
                // Conservative v1: a lifted (per-tick) body holding a raw
                // signal reference invites wiring-per-tick on the DF thread.
                runtimeError("cannot mix ':signal' parameters with lifted signal arguments "
                             "in one call to '" + toUTF8StdString(functionObj->name) + "'");
                return false;
            } else {
                for (size_t pi = 0; pi < paramPositions.size(); ++pi) {
                    int argIndex = paramPositions[pi];
                    if (argIndex < 0) continue;
                    Value arg = peek(callSpec.argCount - 1 - argIndex);
                    const auto& param = funcType.params[pi];
                    std::string pname = param.has_value() ?
                                        toUTF8StdString(param->name) : std::to_string(pi);
                    if (isSignal(arg))
                        sigArgs.push_back(asSignal(arg)->signal);
                    else {
                        if (!resolveValue(arg))
                            return false;
                        // Wiring constants are re-pushed on the DF thread every
                        // tick — freeze so a mutable list/dict/object is never
                        // shared writable across threads (same hazard the
                        // mutable-capture check below blocks for upvalues).
                        constArgs[pname] = createFrozenSnapshot(arg);
                    }
                }
            }
        }

        if (lift) {
            // Check closure upvalues for mutable reference type captures.
            // DF funcs run on the dataflow thread — mutable captures would be
            // unsafely shared between threads.
            ObjClosure* cls = asClosure(closureVal);
            for (size_t i = 0; i < cls->upvalues.size(); ++i) {
                if (cls->upvalues[i].isNil()) continue;
                Value captured = *asUpvalue(cls->upvalues[i])->location;
                if (captured.isObj() && !captured.isConst()) {
                    runtimeError("Dataflow function '" + toUTF8StdString(functionObj->name)
                        + "' captures a mutable reference variable; "
                          "captured variables must be const or primitive types.");
                    return false;
                }
            }

            auto baseName = toUTF8StdString(functionObj->name);
            auto name = df::DataflowEngine::uniqueFuncName(baseName);
            ptr<df::FuncNode> node = roxal::make_ptr<df::FuncNode>(name, closureVal, constArgs, sigArgs);
            // creation provenance: lets introspection correlate this node (and
            // the output signals it mints) back to the lifting call site.  The
            // ctor may have created output signals already, so stamp those too.
            auto liftLoc = currentSourceLocation();
            node->setSrcOrigin(liftLoc.name, liftLoc.line, liftLoc.col);
            node->addToEngine();
            auto outputs = node->outputs(); // creates output signals if they don't exist
            for (auto& outSig : outputs)
                if (outSig && !outSig->hasSrcOrigin())
                    outSig->setSrcOrigin(liftLoc.name, liftLoc.line, liftLoc.col);
            // Gives the new node its first output value -- which EVALUATES the
            // lifted closure, on this thread.  If that evaluation raises, the
            // runtime-error path has already reset this thread's stack and
            // frames, so the operands this call pushed are gone: popping them
            // now walks below the stack base.  In a debug build that throws
            // "Stack underflow"; in a release build pop() has no guard, and
            // the read of stack[-1] is a genuine out-of-bounds access (ASan:
            // heap-buffer-overflow 8 bytes before the value stack).
            dataflowEngine->initializeNode(node);
            if (hasRuntimeError())
                return false;
            popN(callSpec.argCount + 1);
            if (outputs.size() == 1) {
                push(Value::signalVal(outputs[0]));
            } else if (outputs.empty()) {
                push(Value::nilVal());
            } else {
                std::vector<Value> outVals;
                outVals.reserve(outputs.size());
                for(const auto& s : outputs)
                    outVals.push_back(Value::signalVal(s));
                push(Value::listVal(outVals));
            }
            return true;
        }
        // not lifted: fall through to normal Closure dispatch — the wiring
        // func runs once with the signals as first-class argument values
    }

    if (callee.isObj() && objType(callee) == ObjType::OverloadSet) {
        // Runtime overload dispatch: the call survived to runtime because
        // compile-time information was insufficient (e.g. arg pushed via a
        // dynamically-typed local). Pick the best-matching overload using the
        // resolver, then re-dispatch with the chosen closure in place of the
        // OverloadSet on the stack.
        auto* set = asOverloadSet(callee);

        std::vector<OverloadResolver::Candidate> cands;
        cands.reserve(set->closures.size());
        for (const auto& c : set->closures) {
            OverloadResolver::Candidate cand;
            if (c.isObj() && isClosure(c)) {
                auto* fn = asFunction(asClosure(c)->function);
                if (fn->funcType.has_value())
                    cand.funcType = fn->funcType.value();
            }
            cand.target = c;
            cand.isMethod = false;
            cands.push_back(cand);
        }

        std::vector<OverloadResolver::ArgInfo> argInfos;
        argInfos.reserve(callSpec.argCount);
        for (int i = callSpec.argCount - 1; i >= 0; --i) {
            OverloadResolver::ArgInfo info;
            info.type = valueRuntimeType(peek(i));
            argInfos.push_back(info);
        }

        OverloadResolver resolver(this);
        auto rr = resolver.resolve(cands, argInfos,
                                   /*staticDispatchAttempt=*/false,
                                   /*strictMode=*/true);

        if (rr.kind == OverloadResolver::ResolveResult::ResolvedUnique) {
            // Replace the OverloadSet on the stack with the chosen closure
            // and re-dispatch.
            peek(callSpec.argCount) = cands[rr.chosenIndex].target;
            return callValue(cands[rr.chosenIndex].target, callSpec);
        }
        if (rr.kind == OverloadResolver::ResolveResult::Ambiguous) {
            runtimeError(resolver.ambiguityDiagnostic(set->name, cands, rr.tiedIndices, argInfos));
            return false;
        }
        runtimeError(resolver.noMatchDiagnostic(set->name, cands, argInfos));
        return false;
    }

    if (callee.isObj()) {
        switch (objType(callee)) {
            case ObjType::BoundMethod: {
                Value boundValue = callee;
                ObjBoundMethod* boundMethod { asBoundMethod(boundValue) };

                // If the bound method wraps an OverloadSet, resolve here
                // (we now have call args on the stack) and continue with
                // the chosen closure. Same routing for object & actor.
                Value chosenMethodVal = boundMethod->method;
                if (isOverloadSet(chosenMethodVal)) {
                    auto* set = asOverloadSet(chosenMethodVal);
                    std::vector<OverloadResolver::Candidate> cands;
                    cands.reserve(set->closures.size());
                    for (const auto& c : set->closures) {
                        OverloadResolver::Candidate cand;
                        if (isClosure(c)) {
                            auto* fn = asFunction(asClosure(c)->function);
                            if (fn->funcType.has_value()) cand.funcType = fn->funcType.value();
                        }
                        cand.target = c;
                        cand.isMethod = true;
                        cands.push_back(cand);
                    }
                    std::vector<OverloadResolver::ArgInfo> argInfos;
                    argInfos.reserve(callSpec.argCount);
                    for (int i = callSpec.argCount - 1; i >= 0; --i) {
                        OverloadResolver::ArgInfo info;
                        info.type = valueRuntimeType(peek(i));
                        argInfos.push_back(info);
                    }
                    OverloadResolver resolver(this);
                    auto rr = resolver.resolve(cands, argInfos, /*staticDispatchAttempt=*/false, true);
                    if (rr.kind == OverloadResolver::ResolveResult::ResolvedUnique) {
                        chosenMethodVal = cands[rr.chosenIndex].target;
                    } else if (rr.kind == OverloadResolver::ResolveResult::Ambiguous) {
                        runtimeError(resolver.ambiguityDiagnostic(set->name, cands, rr.tiedIndices, argInfos));
                        return false;
                    } else {
                        runtimeError(resolver.noMatchDiagnostic(set->name, cands, argInfos));
                        return false;
                    }
                }

                if (!isActorInstance(boundMethod->receiver)) {
                    thread->currentBoundCall = boundValue;
                    BoundCallGuard guard(thread.get());
                    *(thread->stackTop - callSpec.argCount - 1) = boundMethod->receiver;
                    return call(asClosure(chosenMethodVal), callSpec);
                }
                else {
                    // call to actor method.
                    //  If the caller is the same actor, treat like regular method call
                    //  otherwise, instead of calling on this thread,
                    //  queue the call for the actor thread to handle

                    ActorInstance* inst = asActorInstance(boundMethod->receiver);

                    if (std::this_thread::get_id() == inst->thread_id.load(std::memory_order_acquire)) {
                        // actor to this/self method call
                        thread->currentBoundCall = boundValue;
                        BoundCallGuard guard(thread.get());
                        *(thread->stackTop - callSpec.argCount - 1) = boundMethod->receiver; // FIXME: or inst??
                        return call(asClosure(chosenMethodVal), callSpec);
                    } else {
                        // call to other actor
                        if (!inst->alive.load(std::memory_order_acquire)) {
                            auto methodName = isClosure(chosenMethodVal)
                                ? toUTF8StdString(asFunction(asClosure(chosenMethodVal)->function)->name)
                                : "<overloaded>";
                            auto typeName   = toUTF8StdString(asObjectType(inst->instanceType)->name);
                            runtimeError("method '%s' called on terminated actor of type '%s'",
                                         methodName.c_str(), typeName.c_str());
                            return false;
                        }
                        // Cross-thread actor invocation: substitute the chosen
                        // closure into the bound method so queueCall's marshalling
                        // uses the resolved overload's funcType. (We picked an
                        // overload above; this just makes the existing queue
                        // path see the chosen closure.)
                        if (isOverloadSet(boundMethod->method)) {
                            boundMethod->method = chosenMethodVal;
                        }
                        bool forceCompletionFuture = false;
#ifdef ROXAL_COMPUTE_SERVER
                        // Remote actors always need a completion future so that
                        // wait(for=remoteActor.proc(...)) correctly suspends until
                        // the network round-trip finishes.
                        if (inst->isRemote)
                            forceCompletionFuture = true;
#endif
                        Value future = inst->queueCall(callee, callSpec, &(*thread->stackTop),
                                                       forceCompletionFuture);

                        popN(callSpec.argCount + 1); // args & callee

                        push(future);
                    }

                    return true;
                }
            }
            case ObjType::EventType: {
                ObjEventType* eventType = asEventType(callee);
                size_t payloadCount = eventType->payloadProperties.size();
                std::string eventName = toUTF8StdString(eventType->name);
                bool strict = false;
                if (!thread->frames.empty())
                    strict = (thread->frames.end() - 1)->strict;

                auto argBegin = thread->stackTop - callSpec.argCount;
                std::unordered_map<int32_t, Value> payload;
                std::vector<bool> assigned(payloadCount, false);
                // Initialize payload with default values
                for (size_t i = 0; i < payloadCount; ++i) {
                    const auto& prop = eventType->payloadProperties[i];
                    payload[prop.name.hashCode()] = prop.initialValue;
                }

                auto orderedProps = eventType->orderedPayloadProperties();
                auto assignValue = [&](const ObjEventType::PayloadPropertyView& entry, Value value) -> bool {
                    if (assigned[entry.index]) {
                        runtimeError("Multiple values provided for payload property '" +
                                     toUTF8StdString(entry.property->name) +
                                     "' when constructing event '" + eventName + "'.");
                        return false;
                    }
                    const Value& typeSpec = entry.property->type;
                    if (!value.isNil() && !typeSpec.isNil())
                        value = toType(typeSpec, value, strict);
                    assigned[entry.index] = true;
                    payload[entry.property->name.hashCode()] = value;
                    return true;
                };

                bool ok = true;
                if (callSpec.allPositional) {
                    if (callSpec.argCount > payloadCount) {
                        runtimeError("Event '" + eventName + "' expects at most " +
                                     std::to_string(payloadCount) + " argument" +
                                     (payloadCount == 1 ? "" : "s") + " but " +
                                     std::to_string(callSpec.argCount) + " were provided.");
                        ok = false;
                    } else {
                        for (size_t i = 0; i < callSpec.argCount && ok; ++i) {
                            if (!assignValue(orderedProps[i], *(argBegin + i)))
                                ok = false;
                        }
                    }
                } else {
                    size_t positionalIndex = 0;
                    for (size_t i = 0; i < callSpec.argCount && ok; ++i) {
                        const auto& spec = callSpec.args[i];
                        Value value = *(argBegin + i);
                        if (spec.positional) {
                            while (positionalIndex < orderedProps.size() &&
                                   assigned[orderedProps[positionalIndex].index])
                                ++positionalIndex;
                            if (positionalIndex >= orderedProps.size()) {
                                runtimeError("Too many positional arguments when constructing event '" +
                                             eventName + "'.");
                                ok = false;
                                break;
                            }
                            if (!assignValue(orderedProps[positionalIndex], value)) {
                                ok = false;
                                break;
                            }
                            ++positionalIndex;
                        } else {
                            bool ambiguous = false;
                            auto entry = eventType->findPayloadPropertyByHash15(
                                static_cast<uint16_t>(spec.paramNameHash & 0x7fff), ambiguous);
                            if (ambiguous) {
                                runtimeError("Ambiguous named argument when constructing event '" +
                                             eventName + "'; multiple payload properties share that name hash.");
                                ok = false;
                                break;
                            }
                            if (!entry.has_value()) {
                                runtimeError("Unknown named argument when constructing event '" +
                                             eventName + "'.");
                                ok = false;
                                break;
                            }
                            if (!assignValue(*entry, value)) {
                                ok = false;
                                break;
                            }
                        }
                    }
                }

                if (!ok)
                    return false;

                Value instance = Value::eventInstanceVal(Value::objRef(eventType), std::move(payload));
                *(thread->stackTop - callSpec.argCount - 1) = instance;
                popN(callSpec.argCount);
                return true;
            }
            case ObjType::Type: {
                ObjTypeSpec* ts = asTypeSpec(callee);
                if ((ts->typeValue == ValueType::Object) || (ts->typeValue == ValueType::Actor)) {
                    ObjObjectType* type = asObjectType(callee);
                    if (type->isInterface) {
                        runtimeError("Cannot instantiate interface '" +
                                     toUTF8StdString(type->name) + "'");
                        return false;
                    }
                    #ifdef DEBUG_BUILD
                    // Extend copies ancestor properties into the subtype; the
                    // compiler's forward re-linkage keeps that true for
                    // forward-declared parents.  Detect any gap loudly rather
                    // than let an instance silently lack an inherited field.
                    for (ObjObjectType* anc = type->superType.isNil() ? nullptr : asObjectType(type->superType);
                         anc; anc = anc->superType.isNil() ? nullptr : asObjectType(anc->superType)) {
                        for (const auto& kv : anc->properties) {
                            if (!type->properties.contains(kv.first)) {
                                runtimeError("Internal: type '" + toUTF8StdString(type->name) +
                                             "' lacks inherited property '" + toUTF8StdString(kv.second.name) +
                                             "' of '" + toUTF8StdString(anc->name) +
                                             "' (forward-declaration re-linkage gap)");
                                return false;
                            }
                        }
                    }
                    #endif
                    // Walk the chain to the first level that defines init.
                    // If that level has multiple init overloads, resolve
                    // against the constructor call args.
                    ObjObjectType* tInit = type;
                    const ObjObjectType::MethodOverloadSet* initSet = nullptr;
                    while (tInit != nullptr && initSet == nullptr) {
                        auto it = tInit->methods.find(asStringObj(initString)->hash);
                        if (it != tInit->methods.end() && !it->second.overloads.empty())
                            initSet = &it->second;
                        else
                            tInit = tInit->superType.isNil() ? nullptr : asObjectType(tInit->superType);
                    }

                    const ObjObjectType::Method* initMethod = nullptr;
                    if (initSet) {
                        if (initSet->overloads.size() == 1) {
                            initMethod = &initSet->overloads[0];
                        } else {
                            std::vector<OverloadResolver::Candidate> cands;
                            cands.reserve(initSet->overloads.size());
                            for (const auto& m : initSet->overloads) {
                                OverloadResolver::Candidate c;
                                if (isClosure(m.closure)) {
                                    auto* fn = asFunction(asClosure(m.closure)->function);
                                    if (fn->funcType.has_value()) c.funcType = fn->funcType.value();
                                }
                                c.target = m.closure;
                                c.isMethod = true;
                                cands.push_back(c);
                            }
                            std::vector<OverloadResolver::ArgInfo> argInfos;
                            argInfos.reserve(callSpec.argCount);
                            for (int i = callSpec.argCount - 1; i >= 0; --i) {
                                OverloadResolver::ArgInfo info;
                                info.type = valueRuntimeType(peek(i));
                                argInfos.push_back(info);
                            }
                            OverloadResolver resolver(this);
                            auto rr = resolver.resolve(cands, argInfos, /*staticDispatchAttempt=*/false, true);
                            if (rr.kind == OverloadResolver::ResolveResult::ResolvedUnique) {
                                initMethod = &initSet->overloads[rr.chosenIndex];
                            } else if (rr.kind == OverloadResolver::ResolveResult::Ambiguous) {
                                runtimeError(resolver.ambiguityDiagnostic(toUnicodeString("init"),
                                                                          cands, rr.tiedIndices, argInfos));
                                return false;
                            }
                            // NoMatch: fall through with initMethod==nullptr,
                            // letting the conversion-operator fallback below handle the case.
                        }
                    }

                    // Check for user-defined conversion operator as explicit fallback
                    // (e.g. Quantity(duration) where Duration has operator Quantity())
                    // Tried when there is no init, or init can't directly accept the arg type.
                    if (callSpec.argCount == 1
                        && (isObjectInstance(peek(0)) || isActorInstance(peek(0)))) {
                        // Check if init can handle this argument natively
                        bool initCanHandle = false;
                        if (initMethod && isClosure(initMethod->closure)) {
                            ObjFunction* initFunc = asFunction(asClosure(initMethod->closure)->function);
                            if (initFunc->arity == 1 && initFunc->funcType.has_value()) {
                                auto ftype = initFunc->funcType.value();
                                if (ftype->builtin == type::BuiltinType::Func && ftype->func.has_value()) {
                                    const auto& params = ftype->func.value().params;
                                    if (!params.empty() && params[0].has_value() && params[0]->type.has_value()) {
                                        auto paramBuiltin = params[0]->type.value()->builtin;
                                        // If init expects an object/actor, it can handle obj args
                                        if (paramBuiltin == type::BuiltinType::Object
                                            || paramBuiltin == type::BuiltinType::Actor)
                                            initCanHandle = true;
                                        // If param is untyped, init can handle anything
                                    } else {
                                        // Untyped param — init can handle anything
                                        initCanHandle = true;
                                    }
                                }
                            }
                        }
                        if (!initCanHandle) {
                        Value arg = peek(0);
                        Value instType = isObjectInstance(arg)
                            ? asObjectInstance(arg)->instanceType
                            : asActorInstance(arg)->instanceType;
                        ustring convName = ustring("operator->") + type->name;
                        int32_t convHash = convName.hashCode();
                        Value closure = findConversionMethod(instType, convHash, /*implicitCall=*/false);
                        if (!closure.isNil()) {
                            // Remove callee+arg from stack; set up conversion call
                            popN(callSpec.argCount + 1);
                            thread->pendingConversions.push_back({
                                Thread::PendingConversion::Kind::TypeConversion, Value::nilVal(), arg, thread->frames.size()
                            });
                            thread->conversionInProgress.push_back({arg, thread->frames.size()});
                            push(arg); // push as receiver for method call
                            call(asClosure(closure), CallSpec(0));
                            return true;
                        }
                        }
                    }

                    if (initMethod == nullptr && isExceptionType(type) && callSpec.argCount == 1) {
                        Value msg = peek(0);
                        *(thread->stackTop - callSpec.argCount - 1) = Value::exceptionVal(msg, Value::objRef(type));
                        pop();
                        return true;
                    }

                    Value inst {};
                    if (!type->isActor) {
                        inst = Value::objectInstanceVal(callee);
                        *(thread->stackTop - callSpec.argCount - 1) = inst;
                    }
                    else {
                        inst = Value::actorInstanceVal(callee);

                        // spawn Thread to handle actor method calls
                        ptr<Thread> newThread = Thread::create(domainForThisThread(), ThreadKind::Actor);
                        threads.store(newThread->id(), newThread);
                        newThread->act(inst);

                        *(thread->stackTop - callSpec.argCount - 1) = inst;
                    }
                    bool dictArg = (!type->isActor && callSpec.argCount == 1 && isDict(peek(0)));
                    bool initAcceptsDict = false;

                    auto initClosureObj {initMethod != nullptr ? asClosure(initMethod->closure) : nullptr };
                    auto initFuncObj { initClosureObj != nullptr ? asFunction(initClosureObj->function) : nullptr };

                    if (initFuncObj != nullptr && initFuncObj->funcType.has_value()) {
                        auto ftype = initFuncObj->funcType.value();
                        if (ftype->builtin == type::BuiltinType::Func) {
                            const auto& params = ftype->func.value().params;
                            if (params.size() == 1) {
                                if (!params[0].has_value() || !params[0]->type.has_value())
                                    initAcceptsDict = true;
                                else if (builtinToValueType(params[0]->type.value()->builtin) == std::optional(ValueType::Dict))
                                    initAcceptsDict = true;
                            }
                        }
                    }

                    if (initClosureObj != nullptr && !(dictArg && !initAcceptsDict)) {
                        if (!type->isActor) {
                            bool isNative = initFuncObj != nullptr && initFuncObj->builtinInfo;
                            Value calleeVal;
                            if (isNative) {
                                const auto& info = *initFuncObj->builtinInfo;
                                calleeVal = Value::boundNativeVal(inst, info.function,
                                                                  initFuncObj->funcType.has_value() &&
                                                                     initFuncObj->funcType.value()->func.has_value() ?
                                                                     initFuncObj->funcType.value()->func->isProc : false,
                                                                  initFuncObj->funcType.has_value() ?
                                                                     initFuncObj->funcType.value() : nullptr,
                                                                  info.defaultValues,
                                                                  Value::objRef(initFuncObj));
                            } else {
                                calleeVal = Value::boundMethodVal(inst, initMethod->closure);
                            }
                            *(thread->stackTop - callSpec.argCount - 1) = calleeVal;
                            size_t contDepthBefore = thread->nativeContinuationStack.size();
                            bool ok = callValue(calleeVal, callSpec);
                            // Skip instance restoration only if THIS callValue pushed a
                            // new continuation (i.e., the native init was deferred for param
                            // default/conversion evaluation).  If the stack depth didn't
                            // change, the native init completed synchronously.
                            bool deferredByThisCall = thread->nativeContinuationStack.size() > contDepthBefore;
                            // If the native init raised a Roxal exception (converted from a
                            // C++ exception by callNativeFn's catch), the exception is now
                            // sitting in the result slot and the IP has been moved to the
                            // handler.  Overwriting with `inst` would corrupt the handler's
                            // bound exception, so skip the restoration in that case.
                            bool nativeRaised = thread && thread->lastNativeCallRaised;
                            if (isNative && !deferredByThisCall && !nativeRaised)
                                *(thread->stackTop - 1) = inst; // native init returns instance
                            return ok;
                        } else {
                        bool isNativeInit = initFuncObj != nullptr && initFuncObj->builtinInfo;
                        Value calleeVal;
                        if (isNativeInit) {
                            const auto& info = *initFuncObj->builtinInfo;
                            calleeVal = Value::boundNativeVal(inst, info.function,
                                                              initFuncObj->funcType.has_value() &&
                                                                  initFuncObj->funcType.value()->func.has_value()
                                                                  ? initFuncObj->funcType.value()->func->isProc
                                                                  : false,
                                                              initFuncObj->funcType.has_value()
                                                                  ? initFuncObj->funcType.value()
                                                                  : nullptr,
                                                              info.defaultValues,
                                                              Value::objRef(initFuncObj));
                        } else {
                            auto boundInit = newBoundMethodObj(inst, initMethod->closure);
                            calleeVal = Value::objVal(std::move(boundInit));
                        }
                        ActorInstance* actorInst = asActorInstance(inst);
                        actorInst->queueCall(calleeVal, callSpec, &(*thread->stackTop));
                        popN(callSpec.argCount); // remove init args
                    }
                    } else {
                        if (dictArg) {
                            ObjDict* argDict = asDict(peek(0));
                            ObjectInstance* objInst = asObjectInstance(inst);
                            bool strictConv = false;
                            if (thread->frames.size() >= 1)
                                strictConv = (thread->frames.end()-1)->strict;

                            // Track setter calls needed
                            struct DictSetterCall {
                                Value closure;
                                Value value;
                                CallFrame frame;
                            };
                            std::vector<DictSetterCall> setterFrames;

                            for(const auto& kv : argDict->items()) {
                                if (!isString(kv.first))
                                    continue;
                                ObjString* keyStr = asStringObj(kv.first);
                                int32_t hash = keyStr->hash;

                                // First check if there's a setter method for this property
                                ustring setterName = ustring("__set_") + keyStr->s;
                                Value setterNameValue = Value::stringVal(setterName);
                                ObjString* setterNameStr = asStringObj(setterNameValue);
                                // __set_<prop> is a synthetic name — never overloaded.
                                auto* setterMethod = type->findUniqueMethod(setterNameStr->hash);

                                if (setterMethod) {
                                    // Property has a setter - queue the call
                                    // Type conversion will be handled by the setter
                                    Value setterClosure = setterMethod->closure;

                                    CallFrame setterFrame{};
                                    setterFrame.closure = Value::objRef(asClosure(setterClosure));
                                    setterFrame.startIp = setterFrame.ip = asFunction(asClosure(setterClosure)->function)->chunk->code.begin();
                                    setterFrame.strict = asFunction(asClosure(setterClosure)->function)->strict;
                                    setterFrame.callerStrict = !thread->frames.empty() && thread->frames.back().strict;
                                    setterFrame.isConstructorSetter = true;

                                    setterFrames.push_back(DictSetterCall{setterClosure, kv.second, setterFrame});
                                    continue;
                                }

                                // No setter - look for direct property
                                auto pit = type->properties.find(hash);
                                if (pit == type->properties.end())
                                    continue;
                                const auto& prop { pit->second };
                                if (prop.access != ast::Access::Public)
                                    continue;
                                Value val { kv.second };
                                if (!prop.type.isNil() && isTypeSpec(prop.type)) {
                                    ObjTypeSpec* ts = asTypeSpec(prop.type);
                                    if (ts->typeValue != ValueType::Nil) {
                                        try {
                                            val = toType(ts->typeValue, val, strictConv);
                                        } catch (std::exception& e) {
                                            runtimeError(e.what());
                                            return false;
                                        }
                                    }
                                }
                                // Direct assignment
                                objInst->assignProperty(hash, val);
                            }
                            pop();

                            // Push setter frames if any
                            if (!setterFrames.empty()) {
                                Value savedInstance = pop();
                                thread->pendingConstructorInstance = savedInstance;
                                thread->pendingSetterCount = static_cast<int>(setterFrames.size());
                                thread->pendingConstructorFrameDepth = thread->frames.size();

                                CallFrames::iterator parentFrame = thread->frames.size() > 0 ? thread->frames.end() - 1 : thread->frames.end();

                                for (auto& setterCall : setterFrames) {
                                    Value instForSetter = Value::objRef(objInst);
                                    push(instForSetter);
                                    push(setterCall.value);

                                    auto& frame = setterCall.frame;
                                    frame.slots = &(*(thread->stackTop - 2));
                                    frame.parent = parentFrame;
                                    thread->pushFrame(frame);
                                    thread->frameStart = true;
                                }
                            }
                        } else if (!type->isActor && initMethod == nullptr) {
                            ObjectInstance* objInst = asObjectInstance(inst);

                            std::vector<ObjObjectType::PublicPropertyView> publicProps =
                                type->orderedPublicProperties();

                            std::string typeName = toUTF8StdString(type->name);

                            bool strictConv = false;
                            if (thread->frames.size() >= 1)
                                strictConv = (thread->frames.end()-1)->strict;

                            auto argBegin = thread->stackTop - callSpec.argCount;

                            // Track property assignments: key -> (value, property_name, has_setter)
                            struct PropertyAssignment {
                                Value value;
                                ustring propertyName;
                                bool callSetter;
                            };
                            std::unordered_map<int32_t, PropertyAssignment> assignedValues;
                            assignedValues.reserve(callSpec.argCount);
                            std::unordered_set<int32_t> assignedKeys;

                            // Helper that enforces duplicate/named argument validation and performs
                            // type conversion before storing the value for later assignment.
                            auto assignValue = [&](const ObjObjectType::PublicPropertyView& entry, Value value) -> bool {
                                if (assignedKeys.contains(entry.key)) {
                                    runtimeError("Multiple values provided for property '" +
                                                 toUTF8StdString(entry.property->name) +
                                                 "' when constructing type '" + typeName + "'.");
                                    return false;
                                }
                                if (!entry.property->type.isNil() && isTypeSpec(entry.property->type)) {
                                    ObjTypeSpec* ts = asTypeSpec(entry.property->type);
                                    if (ts->typeValue != ValueType::Nil) {
                                        try {
                                            value = toType(entry.property->type, value, strictConv);
                                        } catch (std::exception& e) {
                                            runtimeError(e.what());
                                            return false;
                                        }
                                    }
                                }
                                assignedKeys.insert(entry.key);
                                assignedValues.emplace(entry.key, PropertyAssignment{value, entry.property->name, false});
                                return true;
                            };

                            bool ok = true;
                            if (callSpec.allPositional) {
                                // No named parameters were present, so the argument order follows the
                                // order of declaration for public properties.
                                if (callSpec.argCount > publicProps.size()) {
                                    runtimeError("Type '" + typeName + "' constructor expects at most " +
                                                 std::to_string(publicProps.size()) +
                                                 " argument" + (publicProps.size() == 1 ? "" : "s") +
                                                 " but " + std::to_string(callSpec.argCount) + " were provided.");
                                    ok = false;
                                } else {
                                    for (size_t i = 0; i < callSpec.argCount && ok; ++i) {
                                        if (!assignValue(publicProps[i], *(argBegin + i)))
                                            ok = false;
                                    }
                                }
                            } else {
                                // When mixed positional/named arguments are present we need to skip
                                // properties that already received a value via a named parameter.
                                size_t positionalIndex = 0;
                                for (size_t i = 0; i < callSpec.argCount && ok; ++i) {
                                    const auto& spec = callSpec.args[i];
                                    Value value = *(argBegin + i);
                                    if (spec.positional) {
                                        while (positionalIndex < publicProps.size() &&
                                               assignedKeys.contains(publicProps[positionalIndex].key))
                                            ++positionalIndex;
                                        if (positionalIndex >= publicProps.size()) {
                                            runtimeError("Too many positional arguments when constructing type '" +
                                                         typeName + "'.");
                                            ok = false;
                                            break;
                                        }
                                        if (!assignValue(publicProps[positionalIndex], value)) {
                                            ok = false;
                                            break;
                                        }
                                        ++positionalIndex;
                                    } else {
                                        bool ambiguous = false;
                                        auto entry = type->findPublicPropertyByHash15(
                                            static_cast<uint16_t>(spec.paramNameHash & 0x7fff),
                                            ambiguous);
                                        if (ambiguous) {
                                            runtimeError("Ambiguous named argument when constructing type '" +
                                                         typeName +
                                                         "'; multiple public properties share that name hash.");
                                            ok = false;
                                            break;
                                        }
                                        if (entry.has_value()) {
                                            // Normal case: property found in public properties
                                            if (!assignValue(*entry, value)) {
                                                ok = false;
                                                break;
                                            }
                                        } else {
                                            // Named parameter didn't match a public property.
                                            // Check if it matches a property with a setter method.
                                            // Search through all methods for one matching "__set_<name>" where <name> hash matches parameter hash
                                            ustring propertyName;
                                            bool foundSetter = false;
                                            int32_t setterMethodHash = 0;

                                            for (const auto& methodPair : type->methods) {
                                                // __set_<prop> setter methods are synthesized from
                                                // property names — never overloaded, so .overloads[0] is fine.
                                                if (methodPair.second.overloads.empty()) continue;
                                                const auto& method = methodPair.second.overloads[0];
                                                ObjFunction* func = asFunction(asClosure(method.closure)->function);
                                                ustring methodName = func->name;

                                                // Check if method name starts with "__set_"
                                                if (methodName.startsWith("__set_")) {
                                                    // Extract property name by removing "__set_" prefix
                                                    ustring propName = methodName.tempSubString(6); // Skip "__set_"

                                                    // Compute hash of property name
                                                    ObjString* propNameStr = asStringObj(Value::stringVal(propName));
                                                    uint16_t propHash = static_cast<uint16_t>(propNameStr->hash & 0x7fff);

                                                    if (propHash == static_cast<uint16_t>(spec.paramNameHash & 0x7fff)) {
                                                        propertyName = propName;
                                                        setterMethodHash = methodPair.first;
                                                        foundSetter = true;
                                                        break;
                                                    }
                                                }
                                            }

                                            if (!foundSetter) {
                                                runtimeError("Unknown named argument when constructing type '" +
                                                             typeName + "'.");
                                                ok = false;
                                                break;
                                            }

                                            // Property has a setter - store for later
                                            // Use setter method hash as key
                                            int32_t propKey = setterMethodHash;

                                            if (assignedKeys.contains(propKey)) {
                                                runtimeError("Multiple values provided for property '" +
                                                             toUTF8StdString(propertyName) +
                                                             "' when constructing type '" + typeName + "'.");
                                                ok = false;
                                                break;
                                            }

                                            assignedKeys.insert(propKey);
                                            assignedValues.emplace(propKey, PropertyAssignment{value, propertyName, true});
                                        }
                                    }
                                }
                            }

                            if (!ok)
                                return false;

                            // Process property assignments: direct assignment for properties without setters,
                            // frame batching for properties with setters (similar to default parameter pattern)
                            struct SetterCall {
                                Value closure;
                                Value value;
                                CallFrame frame;
                            };
                            std::vector<SetterCall> setterFrames;

                            for (const auto& kv : assignedValues) {
                                const auto& assignment = kv.second;

                                if (assignment.callSetter) {
                                    // Property has a setter - prepare to call it
                                    ustring setterName = ustring("__set_") + assignment.propertyName;
                                    Value setterNameValue = Value::stringVal(setterName);
                                    ObjString* setterNameStr = asStringObj(setterNameValue);
                                    auto* setterMethod = type->findUniqueMethod(setterNameStr->hash);

                                    #ifdef DEBUG_BUILD
                                    assert(setterMethod != nullptr);
                                    #endif

                                    Value setterClosure = setterMethod->closure;

                                    // Create frame for setter call (similar to default parameter frames)
                                    CallFrame setterFrame{};
                                    setterFrame.closure = Value::objRef(asClosure(setterClosure));
                                    setterFrame.startIp = setterFrame.ip = asFunction(asClosure(setterClosure)->function)->chunk->code.begin();
                                    setterFrame.strict = asFunction(asClosure(setterClosure)->function)->strict;
                                    setterFrame.callerStrict = !thread->frames.empty() && thread->frames.back().strict;
                                    setterFrame.isConstructorSetter = true;

                                    // Save closure, value, and frame for later
                                    setterFrames.push_back(SetterCall{setterClosure, assignment.value, setterFrame});
                                } else {
                                    // Property without setter - direct assignment to backing field
                                    objInst->assignProperty(kv.first, assignment.value);
                                }
                            }

                            popN(callSpec.argCount);

                            // Push setter frames if any (they execute after object is created)
                            if (!setterFrames.empty()) {
                                // Save instance for later - after setters execute, we'll clean up their results
                                // and push the instance back
                                Value savedInstance = pop(); // Remove instance from stack
                                thread->pendingConstructorInstance = savedInstance;
                                thread->pendingSetterCount = static_cast<int>(setterFrames.size());
                                thread->pendingConstructorFrameDepth = thread->frames.size();

                                // Setter frames should return to the current frame (the one with OpCode::Call)
                                CallFrames::iterator parentFrame = thread->frames.size() > 0 ? thread->frames.end() - 1 : thread->frames.end();

                                for (auto& setterCall : setterFrames) {
                                    // Push instance and value for this setter call
                                    Value instForSetter = Value::objRef(objInst);
                                    push(instForSetter);
                                    push(setterCall.value);

                                    // Update frame slots to point to current stack position
                                    auto& frame = setterCall.frame;
                                    frame.slots = &(*(thread->stackTop - 2)); // Point to instance (receiver)
                                    frame.parent = parentFrame;
                                    thread->pushFrame(frame);
                                    thread->frameStart = true;
                                }
                            }
                        } else if (callSpec.argCount != 0) {
                            runtimeError("Expected 0 arguments for type instantiation, provided " +
                                         std::to_string(callSpec.argCount));
                            return false;
                        }
                    }
                    return true;
                }
                else if (ts->typeValue == ValueType::Enum) {
                    // construct a default enum value for this enum type
                    //  either the label corresponding to 0, or if none, any label
                    //  TODO: add member to type for default value (in OpCode::EnumLabel can store value of first or 0 if declared)
                    ObjObjectType* type = asObjectType(callee);
                    #ifdef DEBUG_BUILD
                    assert(type->isEnumeration);
                    #endif

                    Value value { Value::nilVal() };

                    if (callSpec.argCount == 0) {

                        for(const auto& hashLabelValue : type->enumLabelValues) {
                            const auto& labelValue { hashLabelValue.second };
                            if (labelValue.second.asEnum() == 0) {
                                value = labelValue.second;
                                break;
                            }
                        }
                        if (value.isNil()) { // didn't find an enum label with value 0
                            if (!type->enumLabelValues.empty())
                                //  TODO: consider storing the label ordering so we can select the first one if none has value 0
                                value = type->enumLabelValues.begin()->second.second;
                            else {
                                runtimeError("enum type '"+toUTF8StdString(type->name)+"' has no labels");
                                return false;
                            }
                        }
                    }
                    else if (callSpec.argCount == 1) {
                        Value arg { peek(0) };
                        if (arg.isInt() || arg.isByte()) {
                            int intVal = arg.asInt();
                            auto it = std::find_if(type->enumLabelValues.begin(), type->enumLabelValues.end(),
                                                   [intVal](const auto& p){ return p.second.second.asInt() == intVal; });
                            if (it == type->enumLabelValues.end()) {
                                runtimeError("enum type '"+toUTF8StdString(type->name)+"' has no label with value "+std::to_string(intVal));
                                return false;
                            }
                            value = it->second.second;
                        }
                        // if single arg is an enum of the same type, that is ok, copy it
                        else if (arg.isEnum() && (arg.enumTypeId() == type->enumTypeId)) {
                            value = arg; // fall through to storing return & poping arg below
                        }
                        else if (isString(arg)) {
                            auto hash = asStringObj(arg)->hash;
                            auto it = type->enumLabelValues.find(hash);
                            if (it == type->enumLabelValues.end() || it->second.first != asStringObj(arg)->s) {
                                runtimeError("enum type '"+toUTF8StdString(type->name)+"' has no label '"+toUTF8StdString(asStringObj(arg)->s)+"'");
                                return false;
                            }
                            value = it->second.second;
                        }
                        else if (isSignal(arg)) {
                            // if a signal, sample it and see if we can construct an enum from that
                            auto sample = asSignal(arg)->signal->lastValue();
                            pop(); // switch the arg for the sample
                            push(sample);
                            return callValue(callee, callSpec); // re-call with the sample value
                        }
                        else {
                            runtimeError("Type enum '"+toUTF8StdString(type->name)+"' instantiation requires an int, byte or string label (not "+arg.typeName()+").");
                            return false;
                        }
                    }
                    else {
                        runtimeError("Expected 0 or 1 argument for enum '"+toUTF8StdString(type->name)+"' type instantiation, provided "+std::to_string(callSpec.argCount));
                        return false;
                    }

                    *(thread->stackTop - callSpec.argCount - 1) = value;
                    popN(callSpec.argCount);

                    return true;
                }
                else if (ts->typeValue == ValueType::Vector) {
                    return call(ValueType::Vector, callSpec);
                }
                else if (ts->typeValue == ValueType::Signal) {
                    return call(ValueType::Signal, callSpec);
                }
                else {
                    throw std::runtime_error("unimplemented construction for type '"+to_string(ts->typeValue)+"'");
                }
            }
            case ObjType::Closure: {
                ObjClosure* closure = asClosure(callee);
                ObjFunction* function = asFunction(closure->function);
                if (function->builtinInfo) {
                    const auto& info = *function->builtinInfo;
                    ptr<type::Type> funcType = function->funcType.has_value()
                        ? function->funcType.value() : nullptr;
                    if (nativeCallTimingEnabled_)
                        nativeCallContext_ = function->name;
                    return callNativeFn(info.function, funcType,
                                        info.defaultValues, callSpec,
                                        false, Value::nilVal(), closure->function,
                                        info.resolveArgMask);
                } else {
                    bool cfunc = false;
                    for(const auto& annot : function->annotations) {
                        if (annot->name == "cfunc") { cfunc = true; break; }
                    }
                    if (cfunc) {
#ifdef ROXAL_ENABLE_FFI
                        try {
                            Value result { roxal::callCFunc(closure, callSpec, &*(thread->stackTop - callSpec.argCount)) };
                            *(thread->stackTop - callSpec.argCount - 1) = result;
                            popN(callSpec.argCount);
                            return true;
                        } catch (std::exception& e) {
                            runtimeError(e.what());
                            return false;
                        }
#else
                        // Without FFI the declaration is a docstring-only body, so falling
                        // through to call() would silently return nil.  Fail loudly instead.
                        runtimeError("FFI support not enabled in this build: cannot call @cfunc '"
                                     + toUTF8StdString(function->name) + "'");
                        return false;
#endif
                    }
                    return call(closure, callSpec);
                }
            }
            case ObjType::Native: {
                ObjNative* nativeObj = asNative(callee);
                NativeFn native = nativeObj->function;
                if (nativeCallTimingEnabled_)
                    nativeCallContext_ = ustring("native");
                return callNativeFn(native, nativeObj->funcType,
                                    nativeObj->defaultValues, callSpec,
                                    false, Value::nilVal(), Value::nilVal(),
                                    nativeObj->resolveArgMask);
            }
            case ObjType::BoundNative: {
                Value boundValue = callee;
                ObjBoundNative* bound { asBoundNative(boundValue) };

                // Extract resolveArgMask from declFunction if it has builtinInfo
                uint32_t resolveMask = 0;
                if (isFunction(bound->declFunction)) {
                    ObjFunction* declFunc = asFunction(bound->declFunction);
                    if (declFunc->builtinInfo)
                        resolveMask = declFunc->builtinInfo->resolveArgMask;
                }

                if (nativeCallTimingEnabled_) {
                    if (isFunction(bound->declFunction))
                        nativeCallContext_ = asFunction(bound->declFunction)->name;
                    else
                        nativeCallContext_ = ustring("bound-native");
                }

                if (!isActorInstance(bound->receiver)) {
                    thread->currentBoundCall = boundValue;
                    BoundCallGuard guard(thread.get());
                    *(thread->stackTop - callSpec.argCount - 1) = bound->receiver;
                    NativeFn native = bound->function;
                    return callNativeFn(native, bound->funcType,
                                        bound->defaultValues, callSpec,
                                        true, bound->receiver,
                                        bound->declFunction, resolveMask);
                }
                else {
                    // call to actor native method.
                    //  If the caller is the same actor, treat like regular method call
                    //  otherwise, instead of calling on this thread,
                    //  queue the call for the actor thread to handle

                    ActorInstance* inst = asActorInstance(bound->receiver);

                    if (std::this_thread::get_id() == inst->thread_id.load(std::memory_order_acquire)) {
                        // actor to this/self native method call
                        thread->currentBoundCall = boundValue;
                        BoundCallGuard guard(thread.get());
                        *(thread->stackTop - callSpec.argCount - 1) = bound->receiver;
                        NativeFn native = bound->function;
                        return callNativeFn(native, bound->funcType,
                                            bound->defaultValues, callSpec,
                                            true, bound->receiver,
                                            bound->declFunction, resolveMask);
                    } else {
                        // call to other actor
                        if (!inst->alive.load(std::memory_order_acquire)) {
                            auto typeName = toUTF8StdString(asObjectType(inst->instanceType)->name);
                            runtimeError("native method called on terminated actor of type '%s'",
                                         typeName.c_str());
                            return false;
                        }
                        Value future = inst->queueCall(callee, callSpec, &(*thread->stackTop) );

                        popN(callSpec.argCount + 1); // args & callee

                        push(future);
                        return true;
                    }
                }
            }
            case ObjType::Instance: {
                runtimeError("object instances are not callable.");
                return false;
            }
            case ObjType::Actor: {
                runtimeError("actor instances are not callable.");
                return false;
            }
            default:
                break;
        }
    }
    else if (callee.isType()) {
        auto type { callee.asType() };
        return call(type, callSpec);
    }
    runtimeError("Only functions, builtin-types, objects and actors can be called.");
    return false;
}

namespace {
// RAII: set the calling thread's wait state aside for the duration of a re-entrant
// invoke, then restore it. A native pump (an event loop, processPendingEvents,
// _invoke_method, ...) typically calls back into Roxal while the thread is parked inside
// run()/wait()/await. The callback is a separate activation (see
// Thread::setAsideWaitState()): the dispatch loop refuses to run instructions while the
// thread is asleep or awaiting, so it must start with none of that set -- and whatever it
// waits on, awaits or raises itself must not reach the state of the activation it was
// started above. The whole state moves, not just the sleep flag: a callback that called
// wait() used to clear the parked activation's suspended-wait record along with its own.
// The record itself is kept on the Thread (the collector traces it there); this holds only
// the mark. Restoring to the mark also drops records a failed nested execute() left above
// it.
// An invoke that comes back SUSPENDED -- yielded at its deadline, or paused by the
// debugger -- is still the top activation: its frames stay on the frame stack for a later
// slice to finish, and so does its wait state (a body asleep in wait() has to still be
// asleep when it is resumed). The record then stays set aside, and is restored when the
// activation's bottom frame finally returns or is unwound (opReturn / unwindFrame); a
// completed invoke was already restored there, which the destructor's own restore covers
// only for the paths that never pushed a frame.
// `t` is the thread we are currently executing on (VM::thread), so it cannot be freed
// within the scope. A raw pointer (matching BoundCallGuard above) is deliberate: a strong
// ptr<> would perturb Thread teardown ordering, and capturing the ORIGINAL thread is
// required so we restore the state on the same Thread even if VM::thread is reassigned
// during the nested execute().
struct ParkedInvokeScope {
    Thread* t;
    size_t entryFrames;
    size_t mark;
    explicit ParkedInvokeScope(Thread* th)
        : t(th), entryFrames(th->frames.size()), mark(th->setAsideWaitState(entryFrames)) {}
    ParkedInvokeScope(const ParkedInvokeScope&) = delete;
    ParkedInvokeScope& operator=(const ParkedInvokeScope&) = delete;
    ~ParkedInvokeScope() {
        if (t->frames.size() > entryFrames)
            return;   // suspended: still the top activation
        t->restoreWaitState(mark);
    }
};
}

std::pair<ExecutionStatus,Value> VM::invokeClosure(ObjClosure* closure,
                                                    const std::vector<Value>& args,
                                                    TimePoint deadline)
{
    return invokeClosure(closure, args, std::vector<ustring>{}, deadline);
}

std::pair<ExecutionStatus,Value> VM::invokeClosure(ObjClosure* closure,
                                                    const std::vector<Value>& args,
                                                    const std::vector<ustring>& argNames,
                                                    TimePoint deadline)
{
    // Make this invoke safe to call from a parked native pump (see ParkedInvokeScope).
    ParkedInvokeScope parkedScope(thread.get());

    const size_t entryDepth = thread->stackDepth();

    // Push closure first, then arguments (to match OpCode::Call stack layout)
    push(Value::objRef(closure));
    for(const auto& a : args)
        push(a);
    CallSpec spec(args.size());

    // Named arguments: build the same ArgSpec shape a compiled call site emits
    // (see RoxalCompiler's Call visitor), so paramPositions() resolves them and
    // unsupplied parameters fall back to their declared defaults.
    bool anyNamed = false;
    for (const auto& n : argNames)
        if (!n.isEmpty()) { anyNamed = true; break; }
    if (anyNamed) {
        spec.allPositional = false;
        spec.args.clear();
        for (size_t i = 0; i < args.size(); ++i) {
            CallSpec::ArgSpec aspec {};
            const ustring& name = i < argNames.size() ? argNames[i] : ustring();
            if (name.isEmpty())
                aspec.positional = true;
            else {
                aspec.positional = false;
                aspec.paramNameHash = 0x8000 | (name.hashCode() & 0x7fff);
            }
            spec.args.push_back(aspec);
        }
    }

    // Native closures (builtinInfo) must go through callNativeFn, not call(),
    // because call() sets up a bytecode frame but native closures have no bytecodes.
    ObjFunction* function = asFunction(closure->function);
    if (function->builtinInfo) {
        const auto& info = *function->builtinInfo;
        ptr<type::Type> funcType = function->funcType.has_value()
            ? function->funcType.value() : nullptr;
        if (nativeCallTimingEnabled_)
            nativeCallContext_ = function->name;
        if (!callNativeFn(info.function, funcType, info.defaultValues, spec,
                          false, Value::nilVal(), closure->function))
            return { ExecutionStatus::RuntimeError, Value::nilVal() };
        // callNativeFn stores result in the closure slot and pops args.
        // The result is now at the top of the stack.
        Value result = peek(0);
        pop();
        return { ExecutionStatus::OK, result };
    }

    const size_t entryFrames = thread->frames.size();

    if(!call(closure, spec)) {
        thread->popToDepth(entryDepth);   // call() failed: nobody owns the pushed args
        return { ExecutionStatus::RuntimeError, Value::nilVal() };
    }

    // This frame sits on an otherwise-empty frame stack (or a nested one --
    // either way the pushes above are OURS): mark it so opReturn unwinds its
    // slots on return.  The flag travels WITH the frame, so a call that
    // yields here and completes later in a slice is unwound at its real
    // completion site -- this epilogue never sees it.
    //
    // Mark the CALLEE frame, not frames.back(): when a parameter's default has
    // to be evaluated, call() pushes the callee first and then stacks the
    // default-value frames on top of it.  Flagging the topmost frame would end
    // execute() as soon as a default expression returned -- before the call
    // itself ran -- and leave the callee frame stranded.
    thread->frames[entryFrames].unwindOnReturn = true;

    auto result = execute(deadline, entryFrames + 1);

    // A Yielded (or debugger-Paused) call is still live (resumed via
    // a later slice / on release) and a completed one was unwound by opReturn; only
    // the error path needs local cleanup here (the VM is in fatal-error mode
    // then, but leave the stack sane anyway).
    if (result.first == ExecutionStatus::RuntimeError)
        thread->popToDepth(entryDepth);

    return result;
}

std::pair<ExecutionStatus,Value> VM::invokeMethod(const Value& receiver,
                                                  const ustring& methodName,
                                                  const std::vector<Value>& args,
                                                  TimePoint deadline)
{
    // Receiver must be an object instance (computed getters/setters, model rows, …).
    if (!isObjectInstance(receiver))
        return { ExecutionStatus::RuntimeError, Value::nilVal() };

    // Resolve a single (non-overloaded) user method, walking the inheritance chain.
    const int32_t hash = methodName.hashCode();
    ObjObjectType::Method* method = nullptr;
    for (ObjObjectType* t = asObjectType(asObjectInstance(receiver)->instanceType); t != nullptr; ) {
        method = t->findUniqueMethod(hash);
        if (method != nullptr)
            break;
        t = t->superType.isNil() ? nullptr : asObjectType(t->superType);
    }
    if (method == nullptr || !isClosure(method->closure))
        return { ExecutionStatus::RuntimeError, Value::nilVal() };
    ObjClosure* closure = asClosure(method->closure);
    if (asFunction(closure->function)->builtinInfo)
        return { ExecutionStatus::RuntimeError, Value::nilVal() };  // native methods unsupported

    // Make this invoke safe to call from a parked native pump (see ParkedInvokeScope).
    ParkedInvokeScope parkedScope(thread.get());

    // Stack layout [receiver, args...]: the receiver slot becomes the method's frame
    // slot 0 (`this`) — the same convention bound-method dispatch uses.
    const size_t entryDepth = thread->stackDepth();
    push(receiver);
    for (const auto& a : args)
        push(a);
    const size_t entryFrames = thread->frames.size();
    if (!call(closure, CallSpec(static_cast<int>(args.size())))) {
        thread->popToDepth(entryDepth);   // call() failed: nobody owns the pushed args
        return { ExecutionStatus::RuntimeError, Value::nilVal() };
    }
    // Same slot-ownership contract as invokeClosure: opReturn unwinds this
    // frame on return (including a later slice completing after a yield).
    // Mark and anchor to the CALLEE frame -- default-value frames sit above it.
    thread->frames[entryFrames].unwindOnReturn = true;
    auto result = execute(deadline, entryFrames + 1);
    if (result.first == ExecutionStatus::RuntimeError)
        thread->popToDepth(entryDepth);
    return result;
}



bool VM::invokeFromType(ObjObjectType* type, ObjString* name, const CallSpec& callSpec,
                        const Value& receiver)
{
    // Walk the inheritance chain to find the FIRST level that declares the
    // method name. Subclass declarations shadow parent declarations entirely
    // (Roxal does not merge overload sets across inheritance levels — match
    // existing single-method override semantics).
    ObjObjectType* t = type;
    const ObjObjectType::MethodOverloadSet* setPtr = nullptr;
    while (t != nullptr && setPtr == nullptr) {
        auto it = t->methods.find(name->hash);
        if (it != t->methods.end() && !it->second.overloads.empty())
            setPtr = &it->second;
        else
            t = t->superType.isNil() ? nullptr : asObjectType(t->superType);
    }

    if (setPtr == nullptr) {
        runtimeError("Undefined property '%s'", toUTF8StdString(name->s).c_str());
        return false;
    }

    // Pick the matching overload. With a single overload, fast path. With
    // multiple, run OverloadResolver against the call args on the stack.
    const ObjObjectType::Method* methodPtr = nullptr;
    if (setPtr->overloads.size() == 1) {
        methodPtr = &setPtr->overloads[0];
    } else {
        std::vector<OverloadResolver::Candidate> cands;
        cands.reserve(setPtr->overloads.size());
        for (const auto& m : setPtr->overloads) {
            OverloadResolver::Candidate c;
            if (isClosure(m.closure)) {
                auto* fn = asFunction(asClosure(m.closure)->function);
                if (fn->funcType.has_value())
                    c.funcType = fn->funcType.value();
            }
            c.target = m.closure;
            c.isMethod = true;
            cands.push_back(c);
        }
        std::vector<OverloadResolver::ArgInfo> argInfos;
        argInfos.reserve(callSpec.argCount);
        for (int i = callSpec.argCount - 1; i >= 0; --i) {
            OverloadResolver::ArgInfo info;
            info.type = valueRuntimeType(peek(i));
            argInfos.push_back(info);
        }
        OverloadResolver resolver(this);
        auto rr = resolver.resolve(cands, argInfos,
                                   /*staticDispatchAttempt=*/false,
                                   /*strictMode=*/true);
        if (rr.kind == OverloadResolver::ResolveResult::ResolvedUnique) {
            methodPtr = &setPtr->overloads[rr.chosenIndex];
        } else if (rr.kind == OverloadResolver::ResolveResult::Ambiguous) {
            runtimeError(resolver.ambiguityDiagnostic(name->s, cands, rr.tiedIndices, argInfos));
            return false;
        } else {
            runtimeError(resolver.noMatchDiagnostic(name->s, cands, argInfos));
            return false;
        }
    }
    const auto& methodInfo = *methodPtr;
    if (!isAccessAllowed(methodInfo.ownerType, methodInfo.access)) {
        runtimeError("Cannot access private member '%s'", toUTF8StdString(name->s).c_str());
        return false;
    }
    Value method { methodInfo.closure };

    // Const enforcement for linkMethod-registered native methods
    if (receiver.isConst()) {
        ObjFunction* func = asFunction(asClosure(method)->function);
        if (func->builtinInfo && !func->builtinInfo->noMutateSelf) {
            runtimeError("Cannot call mutating method '%s' on const value.",
                         toUTF8StdString(name->s).c_str());
            return false;
        }
    }

    return call(asClosure(method), callSpec);
}


Value VM::findOperatorMethod(ObjObjectType* type, int32_t hash)
{
    // Operator method dispatch is single-overload by design (the existing
    // tryDispatchBinaryOperator path does its own arg-type compatibility
    // check). We pick the first overload at the deepest matching level.
    ObjObjectType* t = type;
    while (t) {
        if (auto* m = t->firstOverload(hash))
            return m->closure;
        t = t->superType.isNil() ? nullptr : asObjectType(t->superType);
    }
    return Value::nilVal();
}


static bool isImplicitMethod(const Value& closureVal)
{
    return ast::hasModifier(asFunction(asClosure(closureVal)->function)->methodModifiers,
                            ast::MethodModifier::Implicit);
}

Value VM::findConversionMethod(const Value& instanceType, int32_t hash, bool implicitCall)
{
    Value closure = findOperatorMethod(asObjectType(instanceType), hash);
    if (closure.isNil())
        return Value::nilVal();

    if (implicitCall && !isImplicitMethod(closure))
        return Value::nilVal();  // not implicit — require explicit conversion

    return closure;
}


bool VM::canConvertToType(const Value& val, const Value& targetTypeSpec, bool implicitCall) const
{
    // 1. Already the target type?
    if (val.is(targetTypeSpec))
        return true;

    if (!isTypeSpec(targetTypeSpec))
        return false;

    ObjTypeSpec* ts = asTypeSpec(targetTypeSpec);

    // 2. For builtin target types, check if the source can convert via builtin rules
    if (ts->typeValue != ValueType::Object && ts->typeValue != ValueType::Actor
        && ts->typeValue != ValueType::Nil) {

        // Builtin-to-builtin: these generally succeed (int→real, etc.)
        if (!val.isObj() || isString(val))
            return true;

        // Object/actor → builtin: check for user-defined conversion operator
        if (isObjectInstance(val) || isActorInstance(val)) {
            Value instType = isObjectInstance(val)
                ? asObjectInstance(val)->instanceType
                : asActorInstance(val)->instanceType;
            ustring convName = ustring("operator->") + toUnicodeString(to_string(ts->typeValue));
            int32_t convHash = convName.hashCode();
            Value closure = const_cast<VM*>(this)->findConversionMethod(instType, convHash, implicitCall);
            if (!closure.isNil())
                return true;
        }
        return false;
    }

    // 3. For object/actor target types: check constructor-based auto-conversion
    if (ts->typeValue == ValueType::Object || ts->typeValue == ValueType::Actor) {
        ObjObjectType* targetType = asObjectType(targetTypeSpec);

        // Find init method on target type. With overloads, scan all overloads
        // at each level for a single-arg implicit init that accepts our source.
        ObjObjectType* tInit = targetType;
        bool foundImplicitInit = false;
        while (tInit != nullptr && !foundImplicitInit) {
            auto it = tInit->methods.find(asStringObj(initString)->hash);
            if (it != tInit->methods.end()) {
                for (const auto& m : it->second.overloads) {
                    if (!isClosure(m.closure)) continue;
                    ObjFunction* initFunc = asFunction(asClosure(m.closure)->function);
                    if (initFunc->arity == 1 &&
                        ast::hasModifier(initFunc->methodModifiers, ast::MethodModifier::Implicit)) {
                        foundImplicitInit = true;
                        break;
                    }
                }
                if (foundImplicitInit) break;
                // No matching overload at this level; init declared here
                // shadows any in supertypes — stop walking.
                break;
            }
            tInit = tInit->superType.isNil() ? nullptr : asObjectType(tInit->superType);
        }
        if (foundImplicitInit)
            return true;

        // 3b. Fall through: check for user-defined conversion operator on source (object → object)
        if (isObjectInstance(val) || isActorInstance(val)) {
            Value instType = isObjectInstance(val)
                ? asObjectInstance(val)->instanceType
                : asActorInstance(val)->instanceType;
            ustring convName = ustring("operator->") + targetType->name;
            int32_t convHash = convName.hashCode();
            Value closure = const_cast<VM*>(this)->findConversionMethod(instType, convHash, implicitCall);
            if (!closure.isNil())
                return true;
        }
    }

    return false;
}


VM::ConversionOutcome VM::tryConvertValue(
    const Value& val,
    const Value& targetTypeSpec,
    bool strict,
    bool implicitCall,
    Thread::PendingConversion::Kind pendingKind,
    const Value& savedContext)
{
    // 1. Already the target type?
    if (val.is(targetTypeSpec))
        return { ConversionResult::AlreadyCorrectType, Value::nilVal() };

    // Resolve target type: accept both ObjTypeSpec and inline type tags
    ValueType targetVT = ValueType::Nil;
    if (isTypeSpec(targetTypeSpec)) {
        targetVT = asTypeSpec(targetTypeSpec)->typeValue;
    } else if (targetTypeSpec.isType()) {
        targetVT = targetTypeSpec.asType();
    } else {
        return { ConversionResult::Failed, Value::nilVal() };
    }

    ObjTypeSpec* ts = isTypeSpec(targetTypeSpec) ? asTypeSpec(targetTypeSpec) : nullptr;

    // 1b. nil flows into any reference-identity target type. Must come before
    //     the implicit-init constructor branch — otherwise nil would be passed
    //     as the argument to a 1-arg @implicit init, which is never the intent.
    if (val.isNil() && isNilAcceptableTargetType(targetVT))
        return { ConversionResult::ConvertedSync, val };

    // 2. Constructor auto-conversion for Object/Actor target types.
    //    Takes precedence over conversion operators.
    //    Eligible when target type has init with arity==1 and @implicit.
    if (ts && (targetVT == ValueType::Object || targetVT == ValueType::Actor)) {
        ObjObjectType* targetType = asObjectType(targetTypeSpec);
        ObjObjectType* tInit = targetType;
        const ObjObjectType::Method* initMethod = nullptr;
        while (tInit && !initMethod) {
            initMethod = tInit->firstOverload(asStringObj(initString)->hash);
            if (!initMethod)
                tInit = tInit->superType.isNil() ? nullptr : asObjectType(tInit->superType);
        }
        if (initMethod && isClosure(initMethod->closure)) {
            ObjFunction* initFunc = asFunction(asClosure(initMethod->closure)->function);
            if (initFunc->arity == 1 &&
                ast::hasModifier(initFunc->methodModifiers, ast::MethodModifier::Implicit)) {
                // Auto-construct: set up callValue frame
                push(targetTypeSpec);  // callee (type constructor)
                push(val);             // argument
                callValue(targetTypeSpec, CallSpec(1));
                // The PendingConversion is not needed here because callValue for a
                // type constructor leaves the constructed instance on the stack when
                // the init frame returns (the VM's existing constructor machinery
                // handles this). The caller should treat this like NeedsAsyncFrame.
                return { ConversionResult::NeedsAsyncFrame, Value::nilVal() };
            }
        }
        // Object/Actor target with no eligible constructor — fall through to
        // try conversion operators on the source type
    }

    // 3. User-defined conversion operator (source is Object/Actor)
    if ((isObjectInstance(val) || isActorInstance(val))
        && targetVT != ValueType::Nil) {
        Value instType = isObjectInstance(val)
            ? asObjectInstance(val)->instanceType
            : asActorInstance(val)->instanceType;
        // For object/actor targets, use the specific type name (e.g. "operator->Quantity");
        // for builtin targets, use the ValueType name (e.g. "operator->string")
        ustring convName;
        if (ts && (targetVT == ValueType::Object || targetVT == ValueType::Actor))
            convName = ustring("operator->") + asObjectType(targetTypeSpec)->name;
        else
            convName = ustring("operator->") + toUnicodeString(to_string(targetVT));
        int32_t convHash = convName.hashCode();

        // Recursion guard
        bool inProgress = false;
        for (const auto& g : thread->conversionInProgress)
            if (g.receiver.is(val, false)) { inProgress = true; break; }

        if (!inProgress) {
            Value closure = findConversionMethod(instType, convHash, implicitCall);
            if (!closure.isNil()) {
                // Set up async conversion call
                thread->pendingConversions.push_back({
                    pendingKind, savedContext, val, thread->frames.size()
                });
                thread->conversionInProgress.push_back({val, thread->frames.size()});
                push(val); // push as receiver for method call
                call(asClosure(closure), CallSpec(0));
                return { ConversionResult::NeedsAsyncFrame, Value::nilVal() };
            }
        }
    }

    // 4. Builtin conversion fallback
    try {
        Value converted = toType(targetTypeSpec, val, strict);
        return { ConversionResult::ConvertedSync, converted };
    } catch (std::exception&) {
        return { ConversionResult::Failed, Value::nilVal() };
    }
}


bool VM::tryDispatchBinaryOperator(const OperatorHashes& hashes)
{
    Value& rhs = peek(0);
    Value& lhs = peek(1);

    // Fast bail: neither is a user-defined object instance → no overload possible
    // isObjectInstance checks isObj() then obj->type == ObjType::Instance,
    // so strings, lists, vectors, etc. are excluded (they have different ObjTypes).
    if (!isObjectInstance(lhs) && !isObjectInstance(rhs))
        return false;

    Value methodClosure;
    bool swapped = false;

    // Try LHS first: operator<sym> or loperator<sym>
    if (isObjectInstance(lhs)) {
        auto* type = asObjectType(asObjectInstance(lhs)->instanceType);
        methodClosure = findOperatorMethod(type, hashes.op);
        if (methodClosure.isNil())
            methodClosure = findOperatorMethod(type, hashes.lop);
    }

    // If LHS didn't have it, try RHS: operator<sym> (commutative, swap) or roperator<sym>
    if (methodClosure.isNil() && isObjectInstance(rhs)) {
        auto* type = asObjectType(asObjectInstance(rhs)->instanceType);
        methodClosure = findOperatorMethod(type, hashes.op);
        if (!methodClosure.isNil()) {
            swapped = true;
        } else {
            methodClosure = findOperatorMethod(type, hashes.rop);
            if (!methodClosure.isNil()) swapped = true;
        }
    }

    if (methodClosure.isNil())
        return false;

    // Check parameter type compatibility: if the operator method declares a type
    // for its parameter, verify the argument is compatible before dispatching.
    // This prevents e.g. quantity.operator+(other :quantity) from being dispatched
    // when the other operand is a string.
    {
        Value arg = swapped ? lhs : rhs;
        ObjFunction* fn = asFunction(asClosure(methodClosure)->function);
        if (fn->funcType.has_value() && fn->funcType.value()->func.has_value()) {
            auto& params = fn->funcType.value()->func.value().params;
            if (!params.empty() && params[0].has_value() && params[0]->type.has_value()) {
                auto& paramType = params[0]->type.value();
                // For object/actor parameter types, check if arg is that type
                if (paramType->builtin == type::BuiltinType::Object && paramType->obj.has_value()) {
                    if (!arg.is(Value::nilVal()) && isObjectInstance(arg)) {
                        auto* argType = asObjectType(asObjectInstance(arg)->instanceType);
                        auto& expectedName = paramType->obj.value().name;
                        // Walk supertype chain for compatibility
                        bool compatible = false;
                        auto* t = argType;
                        while (t) {
                            if (t->name == expectedName) { compatible = true; break; }
                            t = t->superType.isNil() ? nullptr : asObjectType(t->superType);
                        }
                        if (!compatible)
                            return false;  // parameter type mismatch — skip this operator
                    } else if (!isObjectInstance(arg)) {
                        return false;  // operator expects object type, arg is not an object
                    }
                }
            }
        }
    }

    // Set up stack: [receiver, arg]
    Value r = pop();
    Value l = pop();
    if (!swapped) {
        push(l);  // receiver = lhs
        push(r);  // arg = rhs
    } else {
        push(r);  // receiver = rhs
        push(l);  // arg = lhs
    }

    CallSpec callSpec{1};
    // Even if call() fails, return true to prevent fall-through to built-in dispatch
    // (the error is already set by call())
    call(asClosure(methodClosure), callSpec);
    return true;
}


bool VM::tryDispatchUnaryOperator(int32_t hash)
{
    Value& operand = peek(0);

    if (!isObjectInstance(operand))
        return false;

    auto* type = asObjectType(asObjectInstance(operand)->instanceType);
    Value methodClosure = findOperatorMethod(type, hash);
    if (methodClosure.isNil())
        return false;

    // Stack already has [receiver]. Call with 0 args.
    CallSpec callSpec{0};
    call(asClosure(methodClosure), callSpec);
    return true;
}


bool VM::invokeOverloadAt(ObjString* name, uint16_t overloadIndex, const CallSpec& callSpec)
{
    Value receiver { peek(callSpec.argCount) };

    ObjObjectType* type = nullptr;
    if (isObjectInstance(receiver))
        type = asObjectType(asObjectInstance(receiver)->instanceType);
    else if (isActorInstance(receiver))
        type = asObjectType(asActorInstance(receiver)->instanceType);
    else {
        runtimeError("Internal: InvokeOverloadAt receiver is not an object/actor instance");
        return false;
    }

    // Walk the chain to the first level that defines this method name.
    const ObjObjectType::MethodOverloadSet* setPtr = nullptr;
    for (ObjObjectType* t = type; t; t = t->superType.isNil() ? nullptr : asObjectType(t->superType)) {
        auto it = t->methods.find(name->hash);
        if (it != t->methods.end() && !it->second.overloads.empty()) { setPtr = &it->second; break; }
    }
    if (!setPtr || overloadIndex >= setPtr->overloads.size()) {
        runtimeError("Internal: InvokeOverloadAt index %u out of range for method '%s'",
                     overloadIndex, toUTF8StdString(name->s).c_str());
        return false;
    }
    const auto& methodInfo = setPtr->overloads[overloadIndex];
    if (!isAccessAllowed(methodInfo.ownerType, methodInfo.access)) {
        runtimeError("Cannot access private member '%s'", toUTF8StdString(name->s).c_str());
        return false;
    }

    // Cross-thread actor call dispatch: if the receiver is on a different
    // thread, fall back to the regular invoke() path which queues the call
    // (the queue path needs a BoundMethod-style structure we don't build here).
    if (isActorInstance(receiver)) {
        ActorInstance* inst = asActorInstance(receiver);
        if (std::this_thread::get_id() != inst->thread_id.load(std::memory_order_acquire))
            return invoke(name, callSpec);  // delegate to regular invoke
    }

    return call(asClosure(methodInfo.closure), callSpec);
}


bool VM::invoke(ObjString* name, const CallSpec& callSpec)
{
    Value receiver { peek(callSpec.argCount) };

    if (isObjectInstance(receiver)) {

        ObjectInstance* instance = asObjectInstance(receiver);

        // check to ensure name isn't a prop with a func in it
        auto* prop = instance->findProperty(name->hash);
        if (prop) { // it is a prop
            Value value { prop->value };
            *(thread->stackTop - callSpec.argCount - 1) = value;
            return callValue(value, callSpec);
        }

        return invokeFromType(asObjectType(instance->instanceType), name, callSpec, receiver);
    }
    else if (isActorInstance(receiver)) {
        ActorInstance* instance = asActorInstance(receiver);

        // check to ensure name isn't a prop with a func in it
        auto* prop = instance->findProperty(name->hash);
        if (prop) { // it is a prop
            Value value { prop->value };
            *(thread->stackTop - callSpec.argCount - 1) = value;
            return callValue(value, callSpec);
        }

        // Try to invoke from the actor's type (user-defined methods).
        ObjObjectType* type = asObjectType(instance->instanceType);
        auto methodIt = type->methods.find(name->hash);
        if (methodIt != type->methods.end() && !methodIt->second.overloads.empty()) {
            const auto& set = methodIt->second;
            const ObjObjectType::Method* methodInfo = nullptr;
            if (set.overloads.size() == 1) {
                methodInfo = &set.overloads[0];
            } else {
                std::vector<OverloadResolver::Candidate> cands;
                cands.reserve(set.overloads.size());
                for (const auto& m : set.overloads) {
                    OverloadResolver::Candidate c;
                    if (isClosure(m.closure)) {
                        auto* fn = asFunction(asClosure(m.closure)->function);
                        if (fn->funcType.has_value())
                            c.funcType = fn->funcType.value();
                    }
                    c.target = m.closure;
                    c.isMethod = true;
                    cands.push_back(c);
                }
                std::vector<OverloadResolver::ArgInfo> argInfos;
                argInfos.reserve(callSpec.argCount);
                for (int i = callSpec.argCount - 1; i >= 0; --i) {
                    OverloadResolver::ArgInfo info;
                    info.type = valueRuntimeType(peek(i));
                    argInfos.push_back(info);
                }
                OverloadResolver resolver(this);
                auto rr = resolver.resolve(cands, argInfos,
                                           /*staticDispatchAttempt=*/false,
                                           /*strictMode=*/true);
                if (rr.kind == OverloadResolver::ResolveResult::ResolvedUnique) {
                    methodInfo = &set.overloads[rr.chosenIndex];
                } else if (rr.kind == OverloadResolver::ResolveResult::Ambiguous) {
                    runtimeError(resolver.ambiguityDiagnostic(name->s, cands, rr.tiedIndices, argInfos));
                    return false;
                } else {
                    runtimeError(resolver.noMatchDiagnostic(name->s, cands, argInfos));
                    return false;
                }
            }
            if (!isAccessAllowed(methodInfo->ownerType, methodInfo->access)) {
                runtimeError("Cannot access private member '%s'", toUTF8StdString(name->s).c_str());
                return false;
            }
            Value method { methodInfo->closure };
            return call(asClosure(method), callSpec);
        }

        // Check builtin methods (actors, vectors, matrices, etc.)
        auto vt = receiver.type();
        auto mit = builtinMethods.find(vt);
        if (mit != builtinMethods.end()) {
            auto it = mit->second.find(name->hash);
            if (it != mit->second.end()) {
                const BuiltinMethodInfo& methodInfo = it->second;
                NativeFn fn = methodInfo.function;

                // Const enforcement: reject mutating methods on const receivers
                if (receiver.isConst() && !methodInfo.noMutateSelf) {
                    runtimeError("Cannot call mutating method '%s' on const value.",
                                 toUTF8StdString(name->s).c_str());
                    return false;
                }

                if (nativeCallTimingEnabled_)
                    nativeCallContext_ = name->s;

                if (std::this_thread::get_id() == instance->thread_id.load(std::memory_order_acquire)) {
                    // Same thread - call directly
                    if (methodInfo.funcType) {
                        return callNativeFn(fn, methodInfo.funcType,
                                            methodInfo.defaultValues, callSpec,
                                            true, receiver, methodInfo.declFunction,
                                            methodInfo.resolveArgMask);
                    } else {
                        return callNativeFn(fn, nullptr, {}, callSpec,
                                            true, receiver, methodInfo.declFunction,
                                            methodInfo.resolveArgMask);
                    }
                } else {
                    // Different thread - queue the call
                    if (!instance->alive.load(std::memory_order_acquire)) {
                        auto typeName = toUTF8StdString(asObjectType(instance->instanceType)->name);
                        runtimeError("method '%s' called on terminated actor of type '%s'",
                                     toUTF8StdString(name->s).c_str(), typeName.c_str());
                        return false;
                    }
                    Value callee = Value::boundNativeVal(receiver, fn, methodInfo.isProc,
                                                         methodInfo.funcType, methodInfo.defaultValues,
                                                         methodInfo.declFunction);
                    Value future = instance->queueCall(callee, callSpec, &(*thread->stackTop));

                    popN(callSpec.argCount + 1); // args & receiver
                    push(future);
                    return true;
                }
            }
        }

        runtimeError("Undefined method or property '%s' for actor instance.", toUTF8StdString(name->s).c_str());
        return false;
    }
    else {
        if (receiver.isObj()) {
            auto vt = receiver.type();
            auto mit = builtinMethods.find(vt);
            if (mit != builtinMethods.end()) {
                auto it = mit->second.find(name->hash);
                if (it != mit->second.end()) {
                    const BuiltinMethodInfo& methodInfo = it->second;
                    NativeFn fn = methodInfo.function;

                    // Const enforcement: reject mutating methods on const receivers
                    if (receiver.isConst() && !methodInfo.noMutateSelf) {
                        runtimeError("Cannot call mutating method '%s' on const value.",
                                     toUTF8StdString(name->s).c_str());
                        return false;
                    }

                    if (nativeCallTimingEnabled_)
                        nativeCallContext_ = name->s;
                    if (methodInfo.funcType) {
                        return callNativeFn(fn, methodInfo.funcType,
                                            methodInfo.defaultValues, callSpec,
                                            true, receiver, methodInfo.declFunction,
                                            methodInfo.resolveArgMask);
                    } else {
                        return callNativeFn(fn, nullptr, {}, callSpec,
                                            true, receiver, methodInfo.declFunction,
                                            methodInfo.resolveArgMask);
                    }
                }
            }

            // Dynamic-method hook (after builtin methods): a wrapper Obj (e.g. the
            // qt module's QObject handle) may route an arbitrary method name to
            // native code. A thrown std::exception becomes a catchable Roxal
            // exception, mirroring callNativeFn (~VM.cpp:987-1004). Args are the
            // argCount stack slots below stackTop; result replaces the receiver.
            try {
                Value dynOut;
                Value* dynArgs = &(*thread->stackTop) - callSpec.argCount;
                if (receiver.asObj()->tryInvokeDynamicMethod(name->s, dynArgs, callSpec.argCount, dynOut)) {
                    *(thread->stackTop - callSpec.argCount - 1) = dynOut;
                    popN(callSpec.argCount);
                    return true;
                }
            } catch (std::exception& e) {
                raiseException(Value::exceptionVal(Value::stringVal(toUnicodeString(e.what()))));
                return true;
            }
        }
        runtimeError("Only object or actor instances have methods.");
        return false;
    }
}


namespace {

enum class TensorEwFast { Add, Sub, Mul, Div, Rem };

} // namespace

// In-place tensor(+)scalar for dead temporaries. When the tensor operand on
// the stack is the sole owner of both its object (strong 1, no weak refs) and
// its data buffer (no COW sharing), the result reuses its storage instead of
// allocating a new tensor — expression chains like ((t[a:b] - x) * y + z)
// then allocate once for the slice and mutate in place through the chain.
// Semantics are identical to the allocating kernels in Value.cpp
// (tensorEwMap): result dtype is the operand dtype, elements computed through
// double. Returns false whenever ownership, dtype, operand kinds, or operand
// values (zero divisors) don't allow it; the caller falls through to the
// existing allocating path.
static bool tensorScalarInPlaceFast(Value& tv, const Value& sv, TensorEwFast op)
{
    if (!isTensor(tv) || tv.isConst())
        return false;
    if (!(sv.isInt() || sv.isReal()))
        return false;
    ObjTensor* t = asTensor(tv);
    ObjControl* c = t->control;
    // weak baseline is 1: the strong refs collectively hold one weak ref on
    // the control block; >1 means user weak refs exist
    if (c->strong.load(std::memory_order_acquire) != 1 ||
        c->weak.load(std::memory_order_acquire) != 1)
        return false;
    if (!t->bufferUnique())
        return false;

    int64_t irhs = 0;
    if (op == TensorEwFast::Rem) {
        // mod() converts non-int divisors; keep that on the generic path
        if (!sv.isInt())
            return false;
        irhs = sv.asIntUnchecked();
        if (irhs == 0)
            return false;   // generic path raises the proper error
    }
    const double s = sv.isInt() ? double(sv.asIntUnchecked()) : sv.asRealUnchecked();
    if (op == TensorEwFast::Div && s == 0.0)
        return false;       // generic path raises the proper error

    const int64_t n = t->numel();
    return withTensorDType(t->dtype(), [&]<typename T>() {
        T* o = static_cast<T*>(t->rawDataMut());
        switch (op) {
            case TensorEwFast::Add:
                for (int64_t i = 0; i < n; ++i)
                    o[i] = static_cast<T>(static_cast<double>(o[i]) + s);
                break;
            case TensorEwFast::Sub:
                for (int64_t i = 0; i < n; ++i)
                    o[i] = static_cast<T>(static_cast<double>(o[i]) - s);
                break;
            case TensorEwFast::Mul:
                for (int64_t i = 0; i < n; ++i)
                    o[i] = static_cast<T>(static_cast<double>(o[i]) * s);
                break;
            case TensorEwFast::Div:
                for (int64_t i = 0; i < n; ++i)
                    o[i] = static_cast<T>(static_cast<double>(o[i]) / s);
                break;
            case TensorEwFast::Rem:
                for (int64_t i = 0; i < n; ++i)
                    o[i] = static_cast<T>(static_cast<double>(
                        static_cast<int64_t>(static_cast<double>(o[i])) % irhs));
                break;
        }
    });
}

bool VM::indexValue(const Value& indexable, int subscriptCount)
{
    if (indexable.isObj()) {
        // TODO: move some per-type indexing code into Object or Value
        switch (objType(indexable)) {
            case ObjType::Range: {
                if (subscriptCount != 1) {
                    runtimeError("Range indexing requires a single index.");
                    return false;
                }
                ObjRange* range = asRange(indexable);
                Value index = pop();
                if (!index.isInt()) { // TODO number?
                    runtimeError("Range indexing requires int index.");
                    return false;
                }

                auto rangeLen = range->length();
                if (rangeLen == -1) {
                    runtimeError("Range indexing requires a range with definite limits.");
                    return false;
                }

                if (index.asInt() >= range->length()) {
                    runtimeError("Range index "+toString(index)+" out of bounds.");
                    return false;
                }

                Value value = Value(range->targetIndex(index.asInt()));
                pop(); // discard indexable
                push(value);
                return true;
            }
            case ObjType::String: {
                if (subscriptCount != 1) {
                    runtimeError("String indexing requires a single index.");
                    return false;
                }
                ObjString* str = asStringObj(indexable);
                Value index = pop();
                //std::cout << "VM::indexValue indexable="+toString(indexable)+" index="+toString(index) << std::endl << std::flush;
                try {
                    Value substr { str->index(index) };
                    pop(); // discard indexable
                    push(substr);

                } catch (std::exception& e) {
                    runtimeError(e.what());
                    return false;
                }

                return true;
            }
            case ObjType::List: {
                if (subscriptCount != 1) {
                    runtimeError("List indexing requires a single index.");
                    return false;
                }
                ObjList* list = asList(indexable);
                bool isConstAccess = indexable.isConst();
                Value index = pop();
                try {
                    Value sublist { list->index(index) };
                    // MVCC: propagate const + resolve snapshot for reference-type elements
                    if (isConstAccess && sublist.isObj() && !sublist.isConst()) {
                        auto* token = list->control->snapshotToken;
                        if (token) {
                            // For integer indexing, cache the frozen child back into the list element
                            if (index.isNumber()) {
                                auto idx = index.asInt();
                                auto len = list->length();
                                if (idx < 0) idx = len - (-idx);
                                sublist = resolveConstChild(sublist, token);
                                if (idx >= 0 && idx < len)
                                    list->cacheElement(idx, sublist);
                            } else {
                                sublist = resolveConstChild(sublist, token);
                            }
                        }
                    }
                    pop(); // discard indexable
                    push(sublist);

                } catch (std::exception& e) {
                    runtimeError(e.what());
                    return false;
                }
                return true;
            }
            case ObjType::Vector: {
                if (subscriptCount != 1) {
                    runtimeError("Vector indexing requires a single index.");
                    return false;
                }
                ObjVector* vec = asVector(indexable);
                Value index = pop();
                try {
                    Value subvec { vec->index(index) };
                    pop(); // discard indexable
                    push(subvec);

                } catch (std::exception& e) {
                    runtimeError(e.what());
                    return false;
                }
                return true;
            }
            case ObjType::Matrix: {
                if (subscriptCount == 1) {
                    ObjMatrix* mat = asMatrix(indexable);
                    Value r = pop();
                    try {
                        Value row { mat->index(r) };
                        pop();
                        push(row);
                    } catch (std::exception& e) {
                        runtimeError(e.what());
                        return false;
                    }
                    return true;
                } else if (subscriptCount == 2) {
                    ObjMatrix* mat = asMatrix(indexable);
                    Value col = pop();
                    Value row = pop();
                    try {
                        Value elt { mat->index(row, col) };
                        pop();
                        push(elt);
                    } catch (std::exception& e) {
                        runtimeError(e.what());
                        return false;
                    }
                    return true;
                } else {
                    runtimeError("Matrix indexing requires one or two indices.");
                    return false;
                }
            }
            case ObjType::Tensor: {
                ObjTensor* t = asTensor(indexable);
                try {
                    // The indices sit contiguously on the value stack (first
                    // index deepest) — read them in place instead of popping
                    // into a heap vector on this per-element hot path.
                    const Value* idx0 = &peek(subscriptCount - 1);
                    Value elt = t->index(idx0, static_cast<size_t>(subscriptCount));
                    for (int i = 0; i <= subscriptCount; ++i)
                        pop();  // the indices, then the indexable
                    push(elt);
                } catch (std::exception& e) {
                    runtimeError(e.what());
                    return false;
                }
                return true;
            }
            case ObjType::Dict: {
                if (subscriptCount != 1) {
                    runtimeError("Dict lookup requires a single key index.");
                    return false;
                }
                ObjDict* dict = asDict(indexable);
                Value index = pop();
                if (!dict->contains(index)) {
                    runtimeError("KeyError: key '" + toString(index) + "' not found in dict.");
                    return false;
                }
                Value result { dict->at(index) };
                // MVCC: propagate const + resolve snapshot for reference-type values
                if (indexable.isConst() && result.isObj() && !result.isConst()) {
                    auto* token = dict->control->snapshotToken;
                    if (token) {
                        result = resolveConstChild(result, token);
                        dict->cacheValue(index, result);
                    }
                }
                pop(); // discard indexable
                push(result);
                return true;
            }
            case ObjType::Signal: {
                if (subscriptCount != 1) {
                    runtimeError("Signal indexing requires a single index.");
                    return false;
                }
                Value base = indexable; // copy since we'll pop indexable
                ObjSignal* sig = asSignal(base);
                Value indexVal = pop();
                if (!indexVal.isInt()) {
                    runtimeError("Signal index must be an int.");
                    return false;
                }
                int idx = indexVal.asInt();
                try {
                    if (idx == 0) {
                        pop();
                        push(base);
                    } else if (idx < 0) {
                        auto newSig = sig->signal->indexedSignal(idx);
                        pop();
                        push(Value::signalVal(newSig));
                    } else {
                        runtimeError("Signal index must be 0 or negative.");
                        return false;
                    }
                } catch (std::exception& e) {
                    runtimeError(e.what());
                    return false;
                }
                return true;
            }
            case ObjType::Closure: {
                // indexing a closure occurs in special case of a function that returns a list or dict etc.
                // currently unsupported
                break;
            }
            default:
                break;
        }
        runtimeError("Only strings, lists, ranges, vectors, dicts, matrices, tensors, and signals can be indexed, not type "+objTypeName(indexable.asObj())+".");
        return false;
    }
    runtimeError("Only strings, lists, ranges,vectors, dicts, matrices, tensors, and signals can be indexed, not type "+indexable.typeName()+".");
    return false;
}


bool VM::setIndexValue(const Value& indexable, int subscriptCount, Value& value)
{
    if (indexable.isObj()) {
        // TODO: move some per-type indexing code into Object or Value
        switch (objType(indexable)) {
            case ObjType::Range: {
                runtimeError("Ranges are immutable - cannot be modified.");
                return false;
            }
            case ObjType::String: {
                runtimeError("Strings are immutable - content cannot be modified.");
                return false;
            } break;
            case ObjType::List: {
                if (subscriptCount != 1) {
                    runtimeError("List indexing requires a single index.");
                    return false;
                }
                ObjList* list = asList(indexable);
                Value index = pop();
                try {
                    if (isRange(index) && !isList(value)) {
                        if (!resolveValue(value))
                            return false;
                    }
                    list->setIndex(index, value);
                    pop(); // discard indexable
                } catch (std::exception& e) {
                    runtimeError(e.what());
                    return false;
                }
                return true;
            } break;
            case ObjType::Vector: {
                if (subscriptCount != 1) {
                    runtimeError("Vector indexing requires a single index.");
                    return false;
                }
                ObjVector* vec = asVector(indexable);
                Value index = pop();
                try {
                    if (isRange(index) && !isVector(value)) {
                        if (!resolveValue(value))
                            return false;
                    }
                    vec->setIndex(index, value);
                    pop(); // discard indexable
                } catch (std::exception& e) {
                    runtimeError(e.what());
                    return false;
                }
                return true;
            } break;
            case ObjType::Matrix: {
                if (subscriptCount == 1) {
                    ObjMatrix* mat = asMatrix(indexable);
                    Value r = pop();
                    try {
                        if (isRange(r) && !isMatrix(value)) {
                            if (!resolveValue(value))
                                return false;
                        }
                        mat->setIndex(r, value);
                        pop();
                    } catch (std::exception& e) {
                        runtimeError(e.what());
                        return false;
                    }
                    return true;
                } else if (subscriptCount == 2) {
                    ObjMatrix* mat = asMatrix(indexable);
                    Value col = pop();
                    Value row = pop();
                    try {
                        if ((isRange(row) || isRange(col)) && !isMatrix(value)) {
                            if (!resolveValue(value))
                                return false;
                        }
                        mat->setIndex(row, col, value);
                        pop();
                    } catch (std::exception& e) {
                        runtimeError(e.what());
                        return false;
                    }
                    return true;
                } else {
                    runtimeError("Matrix indexing requires one or two indices.");
                    return false;
                }
            } break;
            case ObjType::Tensor: {
                ObjTensor* t = asTensor(indexable);
                try {
                    // Indices read in place off the stack — see the Index-op
                    // tensor branch; this is the per-element write hot path.
                    const Value* idx0 = &peek(subscriptCount - 1);
                    bool anyRange = false;
                    for (int i = 0; i < subscriptCount; ++i) {
                        if (isRange(idx0[i])) {
                            anyRange = true;
                            break;
                        }
                    }
                    if (anyRange && !isTensor(value)) {
                        if (!resolveValue(value))
                            return false;
                    }
                    t->setIndex(idx0, static_cast<size_t>(subscriptCount), value);
                    for (int i = 0; i <= subscriptCount; ++i)
                        pop();  // the indices, then the indexable
                } catch (std::exception& e) {
                    runtimeError(e.what());
                    return false;
                }
                return true;
            } break;
            case ObjType::Dict: {
                if (subscriptCount != 1) {
                    runtimeError("Dict indexing requires a single index.");
                    return false;
                }
                ObjDict* dict = asDict(indexable);
                Value index = pop();
                try {
                    dict->store(index, value);
                    pop(); // discard indexable
                } catch (std::exception& e) {
                    runtimeError(e.what());
                    return false;
                }
                return true;
            } break;
            default:
                break;
        }
        runtimeError("Only strings, lists, vectors, dicts, matrices, tensors, and signals can be indexed for assignment, not type "+objTypeName(indexable.asObj())+".");
        return false;
    }

    runtimeError("Only strings, lists, vectors, dicts, matrices, tensors, and signals can be indexed for assignment, not type "+indexable.typeName()+".");
    return false;
}


VM::BindResult VM::bindMethod(ObjObjectType* instanceType, ObjString* name)
{
    // Walk the chain to the FIRST level that defines the method name. With
    // overloads, the BoundMethod wraps the whole MethodOverloadSet (as a
    // freshly-allocated ObjOverloadSet) so calls through the bound reference
    // dispatch via callValue's OverloadSet branch.
    ObjObjectType* t = instanceType;
    const ObjObjectType::MethodOverloadSet* setPtr = nullptr;
    while (t != nullptr && setPtr == nullptr) {
        auto it = t->methods.find(name->hash);
        if (it != t->methods.end() && !it->second.overloads.empty())
            setPtr = &it->second;
        else
            t = t->superType.isNil() ? nullptr : asObjectType(t->superType);
    }

    if (setPtr == nullptr)
        return BindResult::NotFound;

    const auto& methodInfo = setPtr->overloads[0];  // representative for access check
    if (!isAccessAllowed(methodInfo.ownerType, methodInfo.access)) {
        runtimeError("Cannot access private member '%s'", toUTF8StdString(name->s).c_str());
        return BindResult::Private;
    }

    Value method;
    if (setPtr->overloads.size() > 1) {
        // Wrap all overloads in an OverloadSet so a call through the bound
        // reference can dispatch on the actual runtime arg types.
        auto setObj = newOverloadSetObj(name->s);
        for (const auto& m : setPtr->overloads)
            setObj->add(m.closure);
        method = Value::objRef(setObj.release());
    } else {
        method = methodInfo.closure;
    }

    if (isClosure(method) && asFunction(asClosure(method)->function)->builtinInfo) {
        ObjClosure* cl = asClosure(method);
        ObjFunction* func = asFunction(cl->function);
        const auto& info = *func->builtinInfo;

        // Const enforcement for linkMethod-registered native methods
        if (peek(0).isConst() && !info.noMutateSelf) {
            runtimeError("Cannot call mutating method '%s' on const value.",
                         toUTF8StdString(name->s).c_str());
            return BindResult::Private; // reuse error return path
        }

        Value boundNative { Value::boundNativeVal(peek(0), info.function,
                                                  func->funcType.has_value() &&
                                                      func->funcType.value()->func.has_value() ?
                                                      func->funcType.value()->func->isProc : false,
                                                  func->funcType.has_value() ?
                                                      func->funcType.value() : nullptr,
                                                  info.defaultValues,
                                                  cl->function) };
        pop();
        push(boundNative);
    } else {
        Value boundMethod { Value::boundMethodVal(peek(0), method) };
        pop();
        push(boundMethod);
    }

    return BindResult::Bound;
}



Value VM::captureUpvalue(Value& local)
{
    auto& openUpvalues = thread->openUpvalues;
    auto begin = openUpvalues.begin();
    auto end = openUpvalues.end();
    auto it { begin };
    while ((it != end) && (asUpvalue(*it)->location > &local)) {
        ++it;
    }

    if (it != end && asUpvalue(*it)->location == &local)
        return *it;

    Value createdUpvalue { Value::upvalueVal(&local) };

    openUpvalues.insert(it, createdUpvalue);

    // TODO: add debug/test code to ensure openUpvalues are decreasing stack order

    return createdUpvalue;
}


void VM::closeUpvalues(Value* last)
{
    auto& openUpvalues = thread->openUpvalues;
    while (!openUpvalues.empty() && (asUpvalue(openUpvalues.front())->location >= last)) {
        Value upvalue = openUpvalues.front();
        ObjUpvalue* upvalueObj = asUpvalue(upvalue);
        upvalueObj->closed = *upvalueObj->location;
        upvalueObj->location = &upvalueObj->closed;
        openUpvalues.pop_front();
    }
}


// execute OpCode::Return
//  returns the call frame's result Value (doesn't push on stack, or update current frame)
Value VM::opReturn()
{
    auto returningFrame { thread->frames.back() };


    // Flag event handler return so processEventDispatch() can advance
    // to the next handler.
    if (returningFrame.isEventHandler)
        thread->eventHandlerJustReturned = true;

    // Flag continuation callback return so processContinuationDispatch() can
    // process the result and continue iteration or finalize.
    if (returningFrame.isContinuationCallback)
        thread->continuationCallbackReturned = true;

    // A module body pushed by OpCode::ImportModule: however it returned
    // (end of file or a module-level `return`), the module is initialized.
    if (returningFrame.initsModule) {
        ObjFunction* fn = asFunction(asClosure(returningFrame.closure)->function);
        if (isModuleType(fn->moduleType))
            asModuleType(fn->moduleType)->initState.store(ObjModuleType::InitState::Done,
                                                          std::memory_order_release);
    }

    Value result = pop();
    closeUpvalues(returningFrame.slots);


    thread->popFrame();

    // The frame a native entered: the invoker's wait state, set aside for
    // this activation, comes back as it ends (see ParkedInvokeScope).  An
    // event handler's is restored by processEventDispatch, once its result
    // has been taken off the stack.
    if (returningFrame.unwindOnReturn)
        thread->restoreWaitStateOwnedBy(thread->frames.size());

    // Unwind the returning frame's slots when a caller frame remains beneath
    // it, OR when the frame was pushed by a re-entrant entry point that owns
    // its slots (see CallFrame::unwindOnReturn).  Plain outermost frames keep
    // their slots -- actor message handlers depend on that.
    if (!thread->frames.empty() || returningFrame.unwindOnReturn) {
        auto popCount = &(*thread->stackTop) - returningFrame.slots;
        // loop to ensure stack Values unref'd
        // TODO: could make popn(n) method
        for(auto i=0; i<popCount; i++)
            pop();
    }

    return result;
}


bool VM::isAccessAllowed(const Value& ownerType, ast::Access access)
{
    if (access == ast::Access::Public)
        return true;

    for(auto it = thread->frames.rbegin(); it != thread->frames.rend(); ++it) {
        ObjFunction* fn = asFunction(asClosure(it->closure)->function);
        if (!fn->ownerType.isNil() && fn->ownerType.isAlive()) {
            if (fn->ownerType == ownerType)
                return true;
        }
    }
    return false;
}



void VM::defineProperty(ObjString* name)
{
    int typeObjOffset = 4;
    if (!isObjectType(peek(typeObjOffset)))
        typeObjOffset = 3;
    #ifdef DEBUG_BUILD
    if (!isObjectType(peek(typeObjOffset)))
        throw std::runtime_error("Can't create property without object or actor type on stack");
    #endif
    ObjObjectType* objType = asObjectType(peek(typeObjOffset));

    if (objType->properties.contains(name->hash))
        throw std::runtime_error("Duplicate property '"+name->toStdString()+"' declared in type "+(objType->isActor?"actor":"object")+" "+toUTF8StdString(objType->name));

    const Value& propertyType { peek(typeObjOffset - 1) };
    Value propertyInitial { peek(typeObjOffset - 2) };
    Value accessVal { peek(typeObjOffset - 3) };
    Value constVal { Value::falseVal() };
    bool hasConstFlag = (typeObjOffset == 4);
    if (hasConstFlag)
        constVal = peek(0);

    // Interfaces may declare concrete `const X = literal` (inherited by
    // implementers); they may NOT declare writable storage.
    if (objType->isInterface) {
        bool isConstFlag = (!constVal.isNil() && constVal.isBool() && constVal.asBool());
        if (!isConstFlag)
            throw std::runtime_error("Interface '"+toUTF8StdString(objType->name)+
                                     "' cannot declare writable storage property '"+name->toStdString()+"'");
    }

    if (!propertyInitial.isNil()) {
        // if the property type is specified, convert the initial value (if given) to the declared propType
        if (!propertyType.isNil() && isTypeSpec(propertyType)) {
            ObjTypeSpec* typeSpec = asTypeSpec(propertyType);
            if (typeSpec->typeValue != ValueType::Nil)
                // TODO: implement & use a canConvertToType()
                propertyInitial = toType(propertyType, propertyInitial, /*strict=*/false);
        }

        // Replace signal with template signal (not added to engine) for type member defaults
        // Note: the original signal was already added to engine during expression evaluation,
        // but will be GC'd when no longer referenced. Template signals are never added to engine.
        if (isSignal(propertyInitial)) {
            auto sig = asSignal(propertyInitial)->signal;
            ptr<df::Signal> templateSig;
            if (sig->isClockSignal()) {
                templateSig = df::Signal::newClockSignalTemplate(sig->frequency());
            } else if (sig->isSourceSignal()) {
                templateSig = df::Signal::newSourceSignalTemplate(sig->frequency(), sig->lastValue());
            } else {
                throw std::runtime_error("cannot use derived signals as member defaults");
            }
            propertyInitial = Value::signalVal(templateSig);
        }
    }

    ast::Access access = (!accessVal.isNil() && accessVal.isBool() && accessVal.asBool()) ? ast::Access::Private : ast::Access::Public;
    bool isConst = (!constVal.isNil() && constVal.isBool() && constVal.asBool());
    ObjObjectType::Property property{};
    property.name = name->s;
    property.type = propertyType;
    // Freeze initial value for const members with const (or untyped) type,
    // so the template is safe to share via type-level access
    if (isConst && (propertyType.isNil() || propertyType.isConst())
        && propertyInitial.isObj() && !propertyInitial.isConst())
        propertyInitial = propertyInitial.constRef();
    property.initialValue = propertyInitial;
    property.access = access;
    property.isConst = isConst;
    property.ownerType = Value::objRef(objType).weakRef();
    objType->properties[name->hash] = property;
    objType->propertyOrder.push_back(name->hash);

    // check module annotations for ctype
    if (!thread->frames.empty()) {
        auto frame = thread->frames.end()-1;
        ObjModuleType* mod = asModuleType(asFunction(asClosure(frame->closure)->function)->moduleType);
        auto itType = mod->propertyCTypes.find(objType->name.hashCode());
        if (itType != mod->propertyCTypes.end()) {
            auto itProp = itType->second.find(name->hash);
            if (itProp != itType->second.end()) {
                auto& declared = objType->properties[name->hash];
                declared.ctype = itProp->second;

#ifdef ROXAL_ENABLE_FFI
                // A `T[N]` whose element is a cstruct has to be resolved here: the ctype is
                // only text, a Roxal list carries no element type, and the FFI marshals
                // during a call where this module namespace is no longer reachable.
                std::string spec = toUTF8StdString(itProp->second);
                std::string base;
                size_t count = 0;
                if (parseCTypeArray(spec, base, count) && !isBuiltinCTypeName(base)) {
                    auto ubase = ustring::fromUTF8(base);
                    auto found = moduleVars().load(ubase.hashCode());
                    if (!found.has_value() || !isObjectType(found.value()))
                        throw std::runtime_error("ctype '" + spec + "' on member '"
                            + toUTF8StdString(name->s) + "': no type named '" + base
                            + "' is declared in this module (declare it before use)");
                    if (!asObjectType(found.value())->isCStruct)
                        throw std::runtime_error("ctype '" + spec + "' on member '"
                            + toUTF8StdString(name->s) + "': '" + base
                            + "' is not a @cstruct type");
                    declared.ctypeElemType = found.value();
                }
#endif // ROXAL_ENABLE_FFI
            }
        }
    }
    popN(hasConstFlag ? 4 : 3);
}


void VM::defineEventPayload(ObjString* name)
{
    #ifdef DEBUG_BUILD
    if (!isEventType(peek(2)))
        throw std::runtime_error("Can't declare event payload without event type on stack");
    #endif

    ObjEventType* eventType = asEventType(peek(2));

    if (eventType->propertyLookup.contains(name->hash))
        throw std::runtime_error("Duplicate event payload '" + name->toStdString() + "' declared in event '" + toUTF8StdString(eventType->name) + "'");

    Value propertyType = peek(1);
    Value initialValue = peek(0);

    if (!initialValue.isNil() && !propertyType.isNil() && isTypeSpec(propertyType)) {
        ObjTypeSpec* spec = asTypeSpec(propertyType);
        if (spec->typeValue != ValueType::Nil) {
            bool strict = false;
            if (!thread->frames.empty())
                strict = (thread->frames.end() - 1)->strict;
            initialValue = toType(propertyType, initialValue, strict);
        }
    }

    // Events cannot have signal members (enforced at compile-time and runtime)
    if (!initialValue.isNil() && isSignal(initialValue)) {
        throw std::runtime_error("events cannot have signal members");
    }

    ObjEventType::PayloadProperty payload { name->s, propertyType, initialValue };
    eventType->payloadProperties.push_back(payload);
    eventType->propertyLookup[name->hash] = eventType->payloadProperties.size() - 1;

    popN(2);
}


void VM::extendEventType()
{
    Value superVal = peek(1);
    Value subVal = peek(0);

    if (!isEventType(superVal) || !isEventType(subVal))
        throw std::runtime_error("Event inheritance requires event types");

    ObjEventType* superType = asEventType(superVal);
    ObjEventType* subType = asEventType(subVal);

    subType->superType = Value::objRef(superType);

    // Idempotent (re-run by the forward re-linkage once a forward-referenced
    // super event has completed): parent payload first, then the sub's own
    // fields -- any entry not present in the parent.  A same-named entry is the
    // inherited copy from an earlier run and is refreshed from the parent.
    //
    // Built whole and then moved into place: PayloadProperty holds Values, and
    // clearing the sub's vector first would leave the ones being carried over
    // reachable only from this C++ local for the duration of the rebuild.
    std::vector<ObjEventType::PayloadProperty> merged;
    merged.reserve(superType->payloadProperties.size() + subType->payloadProperties.size());
    std::unordered_map<int32_t, size_t> lookup;
    for (const auto& prop : superType->payloadProperties) {
        merged.push_back(prop);
        lookup[prop.name.hashCode()] = merged.size() - 1;
    }
    // Entries the sub declared itself start after the ones a previous run
    // inherited -- a collision with the (now complete) super is the same
    // duplicate defineEventProperty reports when the super is declared first.
    for (size_t i = subType->inheritedPayloadCount; i < subType->payloadProperties.size(); ++i) {
        const auto& prop = subType->payloadProperties[i];
        if (lookup.contains(prop.name.hashCode()))
            throw std::runtime_error("Duplicate event payload '" + toUTF8StdString(prop.name) +
                                     "' declared in event '" + toUTF8StdString(subType->name) + "'");
        merged.push_back(prop);
        lookup[prop.name.hashCode()] = merged.size() - 1;
    }
    subType->payloadProperties = std::move(merged);
    subType->propertyLookup = std::move(lookup);
    // Everything present now pre-dates this event's own payload declarations,
    // which the body emits next; a re-run treats the rest as user-declared.
    subType->inheritedPayloadCount = subType->payloadProperties.size();
}


void VM::defineMethod(ObjString* name)
{
    Value method = peek(0);
    #ifdef DEBUG_BUILD
    if (!isClosure(method))
        throw std::runtime_error("Can't create method from non-closure");
    if (!isObjectType(peek(1)))
        throw std::runtime_error("Can't create method without object or actor type on stack");
    #endif
    ObjObjectType* type = asObjectType(peek(1));

    ObjClosure* closure = asClosure(method);
    ObjFunction* function = asFunction(closure->function);
    function->ownerType = Value::objRef(type).weakRef();

    // Append to the overload set. Validate that the new method's signature is
    // distinguishable from existing overloads of the same name — two overloads
    // with identical parameter types and arity are an error (the resolver
    // would always tie them).
    auto& set = type->methods[name->hash];
    if (function->funcType.has_value()) {
        auto newFt = function->funcType.value();
        if (newFt->func.has_value()) {
            auto& newParams = newFt->func.value().params;
            for (const auto& existing : set.overloads) {
                if (!isClosure(existing.closure)) continue;
                auto* exFn = asFunction(asClosure(existing.closure)->function);
                if (!exFn->funcType.has_value() || !exFn->funcType.value()->func.has_value()) continue;
                auto& exParams = exFn->funcType.value()->func.value().params;
                if (exParams.size() != newParams.size()) continue;
                bool same = true;
                for (size_t i = 0; i < exParams.size(); ++i) {
                    auto& a = exParams[i];
                    auto& b = newParams[i];
                    if (a.has_value() != b.has_value()) { same = false; break; }
                    if (!a.has_value()) continue;
                    if (a->type.has_value() != b->type.has_value()) { same = false; break; }
                    if (a->type.has_value() &&
                        a->type.value()->builtin != b->type.value()->builtin) { same = false; break; }
                }
                if (same) {
                    throw std::runtime_error("Duplicate signature for method '"+name->toStdString()+
                                             "' on type '"+toUTF8StdString(type->name)+"'");
                }
            }
        }
    }
    set.overloads.push_back({name->s, method, function->access, function->methodModifiers,
                             Value::objRef(type).weakRef()});

    // Cache the statement-action method's name hash for fast lookup at runtime.
    // Validation: at most one per type.
    if (ast::hasModifier(function->methodModifiers, ast::MethodModifier::StatementAction)) {
        if (type->statementActionMethodHash >= 0 &&
            type->statementActionMethodHash != name->hash) {
            throw std::runtime_error("Type '"+toUTF8StdString(type->name)+
                                     "' declares more than one 'statement action' method");
        }
        // Statement-action methods must be public — clients of the type trigger them.
        if (function->access == ast::Access::Private) {
            throw std::runtime_error("'statement action' method '"+name->toStdString()+
                                     "' on type '"+toUTF8StdString(type->name)+
                                     "' may not be private");
        }
        // Must take no user-visible parameters beyond self.
        // (arity counts user params; self is implicit and not included.)
        if (function->arity != 0) {
            throw std::runtime_error("'statement action' method '"+name->toStdString()+
                                     "' on type '"+toUTF8StdString(type->name)+
                                     "' must take no parameters beyond self");
        }
        type->statementActionMethodHash = name->hash;
    }
    pop();
}


std::string VM::checkInterfaceConformance(ObjObjectType* impl, ObjObjectType* iface)
{
    static const ustring getPrefix("__get_");
    static const ustring setPrefix("__set_");

    auto isAbstract = [](const ObjObjectType::Method& m) {
        return ast::hasModifier(m.methodModifiers, ast::MethodModifier::Abstract);
    };

    // Per-overload conformance: for an abstract method `M(sig)` in the
    // interface, look across the impl chain for a concrete overload of the
    // same name whose signature is compatible (invariant params + covariant
    // return). Synthetic accessor methods (__get_X / __set_X) take 0 or 1
    // params and never have meaningful overload sets, so the legacy "any
    // concrete overload" check is sufficient for them.
    auto findConcreteMethodMatching = [&](int32_t hash,
                                          const ptr<type::Type>& abstractFt) -> bool {
        for (ObjObjectType* t = impl; t; ) {
            auto it = t->methods.find(hash);
            if (it != t->methods.end()) {
                for (const auto& m : it->second.overloads) {
                    if (isAbstract(m)) continue;
                    if (!isClosure(m.closure)) continue;
                    auto* fn = asFunction(asClosure(m.closure)->function);
                    if (!fn->funcType.has_value()) continue;
                    if (OverloadResolver::signatureCompatibleForOverride(
                            abstractFt, fn->funcType.value()))
                        return true;
                }
            }
            t = t->superType.isNil() ? nullptr : asObjectType(t->superType);
        }
        return false;
    };

    auto findAnyConcreteMethod = [&](int32_t hash) -> bool {
        for (ObjObjectType* t = impl; t; ) {
            auto it = t->methods.find(hash);
            if (it != t->methods.end()) {
                for (const auto& m : it->second.overloads) {
                    if (!isAbstract(m)) return true;
                }
            }
            t = t->superType.isNil() ? nullptr : asObjectType(t->superType);
        }
        return false;
    };

    auto findProperty = [&](int32_t hash, bool* outIsConst) -> bool {
        // Extend already copies parent properties into the subtype, so the
        // direct lookup is sufficient. Walking the chain is harmless.
        for (ObjObjectType* t = impl; t; ) {
            auto it = t->properties.find(hash);
            if (it != t->properties.end()) {
                if (outIsConst) *outIsConst = it->second.isConst;
                return true;
            }
            t = t->superType.isNil() ? nullptr : asObjectType(t->superType);
        }
        return false;
    };

    std::vector<std::string> missing;

    // Walk the interface and any interfaces it extends.
    for (ObjObjectType* it = iface; it; ) {
        for (const auto& kv : it->methods) {
            for (const auto& m : kv.second.overloads) {
                if (!isAbstract(m)) continue;

                // Accessor synthesis fallback for __get_X / __set_X — a plain
                // property X on the impl chain satisfies the abstract.
                if (m.name.startsWith(getPrefix) || m.name.startsWith(setPrefix)) {
                    if (findAnyConcreteMethod(kv.first)) continue;
                    ustring plain = m.name.tempSubString(6);
                    bool propIsConst = false;
                    if (findProperty(plain.hashCode(), &propIsConst)) {
                        if (m.name.startsWith(setPrefix) && propIsConst) {
                            std::string disp = toUTF8StdString(plain);
                            missing.push_back("setter for property '" + disp +
                                              "' (implementer's '" + disp + "' is const)");
                        }
                        // satisfied (or already reported)
                        continue;
                    }
                    std::string kind = m.name.startsWith(getPrefix) ? "getter" : "setter";
                    missing.push_back(kind + " for property '" + toUTF8StdString(plain) + "'");
                    continue;
                }

                // Regular method overload: require a signature-compatible
                // concrete impl. If no concrete overload of this name exists
                // at all, fall back to the simple "missing method 'X'" diag
                // (matches the pre-overload error message for backwards
                // compatibility); otherwise list the missing signature.
                if (!isClosure(m.closure) && !m.closure.isNil()) {
                    // m.closure is nil for purely-abstract; that's the normal case.
                }
                ptr<type::Type> absFt = nullptr;
                if (isClosure(m.closure)) {
                    auto* fn = asFunction(asClosure(m.closure)->function);
                    if (fn->funcType.has_value()) absFt = fn->funcType.value();
                }
                if (absFt && findConcreteMethodMatching(kv.first, absFt))
                    continue;

                if (!findAnyConcreteMethod(kv.first)) {
                    missing.push_back("method '" + toUTF8StdString(m.name) + "'");
                } else {
                    missing.push_back("method overload '" +
                                      OverloadResolver::signatureToString(m.name, absFt) + "'");
                }
            }
        }
        it = it->superType.isNil() ? nullptr : asObjectType(it->superType);
    }

    if (missing.empty()) return "";
    std::string out = "Type '" + toUTF8StdString(impl->name) +
        "' does not satisfy interface '" + toUTF8StdString(iface->name) + "':";
    for (const auto& m : missing)
        out += "\n  missing " + m;
    return out;
}


void VM::defineEnumLabel(ObjString* name)
{
    Value value = peek(0);
    #ifdef DEBUG_BUILD
    if (!value.isInt() && !value.isByte())
        throw std::runtime_error("Can only create enum value from int or byte");
    if (!isEnumType(peek(1)))
        throw std::runtime_error("Can't create enum value without enum type on stack");
    #endif
    ObjObjectType* type = asObjectType(peek(1));

     if (type->enumLabelValues.contains(name->hash))
         throw std::runtime_error("Duplicate enum label '"+name->toStdString()+"' declared in type '"+toUTF8StdString(type->name)+"'");

    // convert the value from byte or int to enum
    int32_t intVal = value.asInt();
    if (intVal < std::numeric_limits<int16_t>::min() || intVal > std::numeric_limits<int16_t>::max())
        throw std::runtime_error("Enum label '"+toUTF8StdString(name->s)+"' value out of range for type '"+toUTF8StdString(type->name)+"'");
    Value enumValue {int16_t(intVal), type->enumTypeId};

    type->enumLabelValues[name->hash] = std::make_pair(name->s,enumValue);
    pop();
}




void VM::defineNative(const std::string& name, NativeFn function,
                      ptr<type::Type> funcType,
                      std::vector<Value> defaults,
                      uint32_t resolveArgMask)
{
    ustring uname { toUnicodeString(name) };
    Value funcVal { Value::nativeVal(function, nullptr, funcType, defaults) };
    if (resolveArgMask)
        asNative(funcVal)->resolveArgMask = resolveArgMask;
    globals.storeGlobal(uname,funcVal);
}

void VM::wakeAllThreadsForGC()
{
    // Complete coverage via the ThreadManager index (strong leases; wakes
    // happen outside the registry mutex) -- replaces the former vm.threads /
    // replThread / dataflowEngineThread special-case gathering, and also
    // reaches threads those special cases missed (module-init, deserialized
    // actor, compute-server-spawned).
    ThreadManager::instance().wakeAll();

    // The dataflow engine's run() loop may be dormant on its pending-event
    // condvar (not a Thread sleep) -- rouse it so it reaches its GC poll and
    // parks; otherwise the collection barrier waits out its timed sleep.
    if (dataflowEngine) {
        dataflowEngine->wakeDrain();
    }

    if (thread) {
        thread->wake();
    }
}








void VM::enableOpcodeProfiling(std::string filePath)
{
#ifndef DEBUG_BUILD
    throw std::runtime_error("Opcode profiling is only available in debug builds.");
#else
    std::filesystem::path path = filePath.empty() ? std::filesystem::path("opcode_profile.json")
                                                  : std::filesystem::path(filePath);

    opcodeProfilePath = std::filesystem::absolute(path);

    for (auto& counter : opcodeProfileCounts)
        counter.store(0, std::memory_order_relaxed);

    if (!opcodeProfilePath.empty()) {
        std::error_code ec;
        if (std::filesystem::exists(opcodeProfilePath, ec)) {
            if (ec) {
                emitDiagnostic(
                    "Warning: unable to check opcode profile file '" +
                        opcodeProfilePath.string() + "': " + ec.message(),
                    OutputSeverity::Warning, "vm.opcode-profile");
            } else {
                std::ifstream in(opcodeProfilePath);
                if (in) {
                    std::ostringstream buffer;
                    buffer << in.rdbuf();
                    std::string contents = buffer.str();
                    std::string err;
                    auto json = json11::Json::parse(contents, err);
                    if (err.empty() && json.is_object()) {
                        for (const auto& kv : json.object_items()) {
                            size_t opcodeIndex = 0;
                            try {
                                opcodeIndex = static_cast<size_t>(std::stoul(kv.first));
                            } catch (const std::exception&) {
                                continue;
                            }
                            if (opcodeIndex >= opcodeProfileCounts.size())
                                continue;

                            uint64_t value = 0;
                            const auto& jvalue = kv.second;
                            if (jvalue.is_number()) {
                                double num = jvalue.number_value();
                                if (num >= 0.0) {
                                    value = static_cast<uint64_t>(num);
                                }
                            } else if (jvalue.is_string()) {
                                try {
                                    value = std::stoull(jvalue.string_value());
                                } catch (const std::exception&) {
                                    continue;
                                }
                            }

                            opcodeProfileCounts[opcodeIndex].store(value, std::memory_order_relaxed);
                        }
                    } else if (!err.empty()) {
                        emitDiagnostic(
                            "Warning: failed to parse opcode profile file '" +
                                opcodeProfilePath.string() + "': " + err,
                            OutputSeverity::Warning, "vm.opcode-profile");
                    }
                } else {
                    emitDiagnostic(
                        "Warning: failed to open opcode profile file '" +
                            opcodeProfilePath.string() + "' for reading",
                        OutputSeverity::Warning, "vm.opcode-profile");
                }
            }
        } else if (ec) {
            emitDiagnostic(
                "Warning: unable to check opcode profile file '" +
                    opcodeProfilePath.string() + "': " + ec.message(),
                OutputSeverity::Warning, "vm.opcode-profile");
        }
    }

    opcodeProfilingEnabled.store(true, std::memory_order_release);
#endif
}

void VM::writeOpcodeProfile()
{
#ifndef DEBUG_BUILD
    throw std::runtime_error("Opcode profiling is only available in debug builds.");
#else
    if (!opcodeProfilingEnabled.load(std::memory_order_acquire))
        return;

    std::error_code ec;
    const auto parent = opcodeProfilePath.parent_path();
    if (!parent.empty()) {
        std::filesystem::create_directories(parent, ec);
        if (ec) {
            emitDiagnostic(
                "Warning: failed to create directory for opcode profile file '" +
                    opcodeProfilePath.string() + "': " + ec.message(),
                OutputSeverity::Warning, "vm.opcode-profile");
            return;
        }
    }

    json11::Json::object obj;
    for (size_t i = 0; i < opcodeProfileCounts.size(); ++i) {
        auto value = opcodeProfileCounts[i].load(std::memory_order_relaxed);
        obj[std::to_string(i)] = json11::Json(static_cast<double>(value));
    }

    std::ofstream out(opcodeProfilePath, std::ios::binary | std::ios::trunc);
    if (!out) {
        emitDiagnostic(
            "Warning: failed to open opcode profile file '" +
                opcodeProfilePath.string() + "' for writing.",
            OutputSeverity::Warning, "vm.opcode-profile");
        return;
    }

    json11::Json json(obj);
    out << json.dump();
    if (!out) {
        emitDiagnostic(
            "Warning: failed to write opcode profile file '" +
                opcodeProfilePath.string() + "'.",
            OutputSeverity::Warning, "vm.opcode-profile");
    }
#endif
}


// ---------------------------------------------------------------------------
// Threaded dispatch (labels-as-values / computed goto), hybrid form.
//
// The switch remains the dispatcher for the loop-top entry, for cold opcodes,
// and for non-GNU compilers.  What threading adds is a fast RE-dispatch
// trampoline at the point where a handler's `break` lands: when no
// inter-instruction work is pending, fetch/decode the next opcode and jump
// straight to its handler through a 128-entry label table -- skipping the
// entire post-switch epilogue and loop-top preamble (~15 rarely-taken branches
// plus the frameStart store and frame refresh).  Handler bodies need no
// threading awareness: `break` is correct everywhere and takes the full path.
// Hot opcodes carry a ROX_LBL(name) label on their case line; every other
// table slot routes to dispatch_via_switch, which re-dispatches through the
// switch (one extra jump on <3% of dispatches).
//
// Disabled automatically for non-GNU compilers, under DEBUG_TRACE_EXECUTION
// (which needs the per-instruction loop-top trace), or explicitly with
// -DROXAL_NO_THREADED_DISPATCH; all macros then compile to nothing, leaving
// plain switch dispatch.
#if (defined(__GNUC__) || defined(__clang__)) && !defined(ROXAL_NO_THREADED_DISPATCH) && !defined(DEBUG_TRACE_EXECUTION)
  #define ROXAL_THREADED_DISPATCH 1
  #define ROX_LBL(name) op_##name:
#else
  #define ROXAL_THREADED_DISPATCH 0
  #define ROX_LBL(name)
#endif

#if ROXAL_THREADED_DISPATCH
namespace {
// 128 entries: the opcode byte is masked with ~DoubleByteArg (0x7f) before
// indexing, and OpCode::_Last < 128 (static_assert in Chunk.h), so any value
// (including invalid bytecode) lands in-table; unlisted slots fall back to the
// switch, whose `default:` reports invalid opcodes exactly as before.
struct DispatchTable { const void* e[128]; };
DispatchTable makeDispatchTable(const void* fallback,
        std::initializer_list<std::pair<int, const void*>> direct)
{
    DispatchTable t;
    for (auto& p : t.e) p = fallback;
    for (const auto& d : direct) t.e[d.first] = d.second;
    return t;
}
} // namespace
#endif

// Render one side of a failed assert's comparison.  Strings are quoted so that
// a whitespace or empty-string difference is visible, and anything long is
// clipped -- a failure message has to stay readable.
static std::string assertOperandRepr(const Value& v)
{
    constexpr size_t MaxRepr = 200;
    std::string text = isString(v)
        ? ("'" + toUTF8StdString(asStringObj(v)->s) + "'")
        : roxal::toString(v);
    if (text.size() > MaxRepr)
        text = text.substr(0, MaxRepr) + "...";
    return text;
}

std::pair<ExecutionStatus,Value> VM::execute(TimePoint deadline, size_t baseFrameDepth)
{
    if (thread->frames.empty() ||
        asFunction(asClosure(thread->frames.back().closure)->function)->chunk->code.size() == 0)
        return std::make_pair(ExecutionStatus::OK, Value::nilVal()); // nothing to execute

    // The interrupt word this execution observes is its THREAD'S DOMAIN's --
    // a program run's own, a REPL session's own, or the service domain's
    // (which aliases VM::interrupts_, so a default-domain thread reads the
    // same atomic it always has).  Cached once here: the per-instruction
    // check below reads through one register-held pointer, the same cost as
    // the member load it replaces.  (Reading thread->domain->word_ at every
    // instruction instead measured 2-3% on dispatch_micro.)
    std::atomic<uint32_t>* const word = &thread->domain->interrupts();

    // Debugger admission gate: checked at the very top -- before ANY
    // re-entry mutation and before GC registration -- so a paused RT host
    // re-entering is enter-see-stopped-return with nothing
    // mutated.  RT/deadline callers observe a pending stop as an immediate
    // Paused; non-RT callers park inside and proceed on release.  Nested
    // re-entries skip admission (the outermost level owns it); the fast path
    // is one plain-int test plus one CAS.
    if (thread->debugExecNesting == 0) {
        bool admitted;
        auto expectIdle = Thread::DebugOwnership::Idle;
        if ((word->load() & ExecutionDomain::IntrDebugStop) == 0
            && thread->debugOwnership.compare_exchange_strong(
                   expectIdle, Thread::DebugOwnership::Executing,
                   std::memory_order_acq_rel)) {
            admitted = true;   // fast path: no stop pending, ownership claimed
        } else {
            const bool rtNoPark = SimpleMarkSweepGC::inGCYieldSectionOnThisThread()
                                  || thread->rtYieldOnGC
                                  || deadline != TimePoint::max();
            admitted = stopCoordinator().admitOrPark(*thread, !rtNoPark);
        }
        if (!admitted)
            return std::make_pair(ExecutionStatus::Paused, Value::nilVal());
    }
    Thread::DebugExecScope debugExecScope(*thread);

    // Must this execution run to completion?  One that has a deadline returns
    // to a caller that resumes it, and the outermost one on its thread is
    // re-entered by its driver -- both may yield or pause.  A NESTED one with
    // no deadline was invoked from native code (a lift's first evaluation, a
    // signal's set() evaluating an island, any callback) whose invoker
    // expects it to finish and cannot resume it: yielding or pausing would
    // strand its frames on the invoker's stack, to be run later as the
    // invoker's own code.  It completes like a native call does -- a long one
    // makes the host's slice overrun, reported on return.  Where an RT
    // caller would yield for a collection, it instead continues inside a GC
    // yield section (no collection can start while the section is held) and
    // otherwise parks at the safepoint like any non-RT execution; it leaves
    // debugger stops to the enclosing execution's next boundary.
    const bool mustComplete = deadline == TimePoint::max() && thread->execute_depth > 0;
    auto rtYieldForGC = [&]() {
        return !mustComplete
            && (SimpleMarkSweepGC::inGCYieldSectionOnThisThread() || thread->rtYieldOnGC);
    };
    auto mayPark = [&]() {
        return !(mustComplete && SimpleMarkSweepGC::inGCYieldSectionOnThisThread());
    };
    const bool debugStopsDeferred = mustComplete
        && (SimpleMarkSweepGC::inGCYieldSectionOnThisThread() || thread->rtYieldOnGC);

    SimpleMarkSweepGC& valueGC = SimpleMarkSweepGC::instance();
    // A re-entrant execute() on the SAME physical thread — e.g. a native pump (an event
    // loop, processPendingEvents) invoking a Roxal callback, or _invoke_method calling a
    // user method — must NOT register as a second GC thread. The safepoint head-count
    // (threadsAtSafepoint_ >= activeThreads_) would then require this one physical thread
    // to be "at a safepoint" twice, so a gc() inside the nested call waits forever for the
    // parked outer frame. Only the OUTERMOST execute() per Thread joins the head-count;
    // nested calls run under the registration the outer frame already holds. (execute_depth
    // is still 0 here — it is incremented just below — so this reliably detects the outer.)
    // RT yield-out — checked BEFORE onThreadEnter(): a section/rtYieldOnGC
    // thread must return without touching GC state at all.  onThreadEnter
    // takes the GC mutex, which a running collection holds through the whole
    // mark+sweep — entering it here would block the RT thread for the
    // duration of the collection (RT overrun) even though it intends to
    // yield.  NOTE: rtYieldOnGC ALONE only narrows this window (a request
    // can land between this check and onThreadEnter); hard-RT hosts must
    // wrap the whole slice in a GCYieldScope, whose section count blocks a
    // collection from starting at all while the slice runs.
    if (rtYieldForGC() &&
        (valueGC.isCollectionRequested() || valueGC.isCollectionInProgress())) {
        return std::make_pair(ExecutionStatus::Yielded, Value::nilVal());
    }
    // A thread already registered as a GC ExternalParticipant (e.g. the dataflow
    // actor thread, whose whole run() loop holds one) must not register AGAIN
    // here: participant + onThreadEnter would count it twice in activeThreads_,
    // but it can only park once — the collection barrier would never be
    // satisfied. Its participant registration already covers this execute().
    //
    // A thread inside an RT GC-yield section skips registration too:
    // onThreadEnter/onThreadExit take the GC mutex (hard-RT paths must not
    // block on it, however briefly), and registration would buy nothing --
    // the collection barrier is already gated by rtSectionCount_, and the
    // thread's interpreter roots are traced via the thread registry /
    // replThread regardless of registration.
    // Participants nest naturally via the context's depth counter, so
    // a participant thread entering execute just deepens its one context --
    // the old double-registration hazard cannot exist.
    const bool outermostExecute = (thread->execute_depth == 0)
        && !SimpleMarkSweepGC::inGCYieldSectionOnThisThread();
    if (outermostExecute)
        valueGC.onThreadEnter();
    struct ThreadExecutionGuard {
        SimpleMarkSweepGC& gc;
        bool active;
        ~ThreadExecutionGuard() { if (active) gc.onThreadExit(); }
    } executionGuard{valueGC, outermostExecute};

    if (valueGC.isCollectionRequested()) {
        // RT yield-out: a thread inside an RT GC-yield section (or a Thread a
        // host flagged rtYieldOnGC) must never PARK -- the collection barrier
        // waits on its own section (deadlock), and an RT host cannot tolerate
        // a stop-the-world pause.  Yield back to the host instead; the
        // executionGuard dtor runs onThreadExit so the barrier doesn't count
        // us, and this Thread's frames stay rooted via the threads registry.
        // Resumption is the normal Yielded path.
        if (rtYieldForGC()) {
            return std::make_pair(ExecutionStatus::Yielded, Value::nilVal());
        }
        if (mayPark())
            valueGC.safepoint(*thread);
    }

    // Track execution depth for nested calls.  Every exit from here on --
    // return, yield, pause, and each of the error returns -- restores it: a
    // thread that survives an error (the engine's actor thread after a
    // node's uncaught exception) must not keep a phantom nesting level,
    // which would change its later frame-floor and GC-registration decisions.
    thread->execute_depth++;
    struct ExecuteDepthScope {
        Thread* t;
        ~ExecuteDepthScope() { if (t->execute_depth > 0) t->execute_depth--; }
    } executeDepthScope { thread.get() };
    size_t frame_depth_on_entry =
        (baseFrameDepth == SIZE_MAX) ? thread->frames.size() : baseFrameDepth;

    // Deadline-based yielding support
    const bool hasDeadline = (deadline != TimePoint::max());
    auto yieldReturn = std::make_pair(ExecutionStatus::Yielded, Value::nilVal());
    nativeCallDeadline_ = deadline; // expose to callNativeFn() for timing

    auto frame { thread->frames.end()-1 };

    uint8_t instructionByte {};
    OpCode instruction {};

    // does the next instruction OpCode expect 2 bytes or 1 byte for it's argument in the Chunk?
    //  (used by read* lambdas below)
    bool singleByteArg = true;

    auto readByte = [&]() -> uint8_t {
        #ifdef DEBUG_BUILD
            if (frame->ip == asFunction(asClosure(frame->closure)->function)->chunk->code.end())
                throw std::runtime_error("Invalid IP");
        #endif
        return *frame->ip++;
    };

    auto readShort = [&]() -> uint16_t {
        #ifdef DEBUG_BUILD
            if (frame->ip == asFunction(asClosure(frame->closure)->function)->chunk->code.end())
                throw std::runtime_error("Invalid IP");
        #endif
        frame->ip += 2;
        return (frame->ip[-2] << 8) | frame->ip[-1];
    };

    auto readConstant = [&]() -> Value {
        #ifdef DEBUG_BUILD
            auto index { Chunk::size_type(singleByteArg ? readByte() : (readByte() << 8) + readByte()) };
            auto constantsSize = asFunction(asClosure(frame->closure)->function)->chunk->constants.size();
            if (index >= constantsSize)
                throw std::runtime_error("Chunk instruction read constant invalid index ("+std::to_string(index)+") into constants table (size "+std::to_string(constantsSize)+") for instruction "+std::to_string(instructionByte)+(singleByteArg?"":" (2 byte arg)"));
            return asFunction(asClosure(frame->closure)->function)->chunk->constants.at(index);
        #else
            return asFunction(asClosure(frame->closure)->function)->chunk->constants[Chunk::size_type(singleByteArg ? readByte() : (readByte() << 8) + readByte())];
        #endif
    };

    auto readString = [&]() -> ObjString* {
        #ifdef DEBUG_BUILD
        auto constant { readConstant() };
        debug_assert_msg(isString(constant), (std::string("Chunk instruction read string expected a string constant, got ")+constant.typeName()).c_str());
        return asStringObj(constant);
        #else
          return asStringObj(readConstant());
        #endif
    };


    auto binaryOp = [&](std::function<Value(Value, Value)> op) {
        Value rhs = pop();
        Value lhs = pop();
        push( op(lhs,rhs) );
    };

    // Convert a native zero-divisor error into a catchable Roxal
    // ZeroDivisionError and resume at the handler. Returns true when execute()
    // must bail out with errorReturn instead: either the raise became a fatal
    // uncaught error, or it exhausted every frame inside an actor call and was
    // stashed for forwarding through the actor's return future (frames/stack
    // have been reset — continuing to dispatch would run on a dead frame).
    // Mirrors the frames-empty handling in OpCode::Throw.
    auto handleZeroDivision = [&](const char* msg) -> bool {
        raiseZeroDivisionError(msg);
        if (hasRuntimeError() || thread->frames.empty() || thread->deferredFatal.active)
            return true;
        frame = thread->frames.end()-1;
        return false;
    };

    auto unwindFrame = [&]() {
        auto f = thread->frames.back();
        closeUpvalues(f.slots);
        size_t popCount = &(*thread->stackTop) - f.slots;
        for(size_t i=0;i<popCount;i++) pop();
        thread->popFrame();
    };


    #if defined(DEBUG_TRACE_EXECUTION)
    std::cout << std::endl << "== executing ==" << std::endl;
    #endif

    auto errorReturn = std::make_pair(ExecutionStatus::RuntimeError,Value::nilVal());

    auto finalizeWaitSuspension = [&]() {
        if (!(thread->waitSuspension.active() &&
              thread->waitSuspension.resultSlot &&
              !thread->threadSleep &&
              thread->awaitedFuture.isNil() &&
              thread->pendingWaitFor.isNil() &&
              thread->frames.size() == thread->waitSuspension.frameDepth))
            return;

        auto& waitSusp = thread->waitSuspension;
        Value finalResult = Value::nilVal();
        switch (waitSusp.resultMode) {
            case Thread::WaitSuspension::ResultMode::None:
            case Thread::WaitSuspension::ResultMode::Nil:
                break;
            case Thread::WaitSuspension::ResultMode::StoredValue:
            case Thread::WaitSuspension::ResultMode::PendingWaitTarget:
                finalResult = waitSusp.storedValue;
                break;
        }

        *(waitSusp.resultSlot) = finalResult;
        // the call's arguments: everything above its callee slot
        size_t itemsToPop = static_cast<size_t>(&*thread->stackTop - (waitSusp.resultSlot + 1));
        popN(itemsToPop);
        waitSusp.clear();
    };


#if ROXAL_THREADED_DISPATCH
    // Completeness contract for the fast re-dispatch trampoline: this ORs
    // EVERY condition the loop-top preamble and the post-switch epilogue act
    // on.  If any is set, the trampoline yields to the full path, which
    // handles it exactly as before.  Adding new inter-instruction work to the
    // loop requires adding its trigger here.  Atomic loads use the same
    // memory orderings as the sites they mirror.
    // A deadline-limited (sliced) execution that is blocked -- asleep in
    // wait(), or awaiting a future -- yields where the unbounded one would
    // block.  The blocking path, once woken, falls through to the epilogue's
    // processEventDispatch(), which starts a due handler, a `wait ... until`
    // interrupt, or an anyof() relay; yielding straight away instead starved
    // every event a sliced program got while blocked.  So dispatch first, as
    // the woken blocking path would.  Returns false on a dispatch error.
    auto dispatchEventsBeforeBlockedYield = [&]() -> bool {
        // (Never over an unfinished continuation hand-off: that must be taken
        // first, by the epilogue or the next slice's entry -- see the
        // epilogue's ordering note.)
        if (thread->pendingEventCount.load(std::memory_order_acquire) != 0
            && !thread->eventDispatch.active && !thread->continuationCallbackReturned
            && !isExitRequested())
            return processEventDispatch();
        return true;
    };

    auto interInstrWorkPending = [&]() -> unsigned {
        return (unsigned)word->load()                                  // interrupt word: RuntimeError (loop top) | Exit (suspension guard + event dispatch) | debug bits
             | (unsigned)valueGC.isCollectionRequested()               // epilogue: GC safepoint
             | (unsigned)thread->threadSleep.load()                    // suspension guard + epilogue park
             | (unsigned)thread->awaitedFuture.isNonNil()              // suspension guard + epilogue await
             | (unsigned)thread->pendingWaitFor.isNonNil()             // suspension guard + epilogue resolve
             | thread->waitSuspension.activeBits()                     // suspension guard + epilogue finalize
             | (unsigned)(thread->pendingSetterCount > 0)              // frame-boundary guard
             | (unsigned)!thread->pendingConversions.empty()           // frame-boundary guard
             | (unsigned)!thread->conversionInProgress.empty()         // frame-boundary guard
             | (unsigned)thread->frameStart                            // loop top: frame-entry setup
             | (unsigned)thread->eventHandlerJustReturned              // epilogue: event dispatch
             | (unsigned)(thread->pendingEventCount.load(std::memory_order_acquire) != 0)
             | (unsigned)thread->continuationCallbackReturned          // epilogue: continuation dispatch
             | (unsigned)(hostEventLoop_ != nullptr)                   // epilogue: host UI pump
             | (unsigned)hasDeadline;                                  // epilogue: deadline check
    };

    // Hot-opcode table (>=97% of dynamic dispatches per opcode_profile.json on
    // dispatch_micro + call_micro + raycaster_bench); everything else re-enters
    // the switch.  Thread-safe one-time init (magic static); label addresses
    // are constant across calls and threads.
    static const DispatchTable dispatchTable = makeDispatchTable(
        &&dispatch_via_switch, {
        {int(OpCode::Nop),          &&op_Nop},
        {int(OpCode::Constant),     &&op_Constant},
        {int(OpCode::ConstNil),     &&op_ConstNil},
        {int(OpCode::ConstTrue),    &&op_ConstTrue},
        {int(OpCode::ConstFalse),   &&op_ConstFalse},
        {int(OpCode::ConstInt0),    &&op_ConstInt0},
        {int(OpCode::ConstInt1),    &&op_ConstInt1},
        {int(OpCode::Pop),          &&op_Pop},
        {int(OpCode::Dup),          &&op_Dup},
        {int(OpCode::GetLocal),     &&op_GetLocal},
        {int(OpCode::SetLocal),     &&op_SetLocal},
        {int(OpCode::MoveLocal),    &&op_MoveLocal},
        {int(OpCode::GetModuleVar), &&op_GetModuleVar},
        {int(OpCode::SetModuleVar), &&op_SetModuleVar},
        {int(OpCode::Add),          &&op_Add},
        {int(OpCode::Subtract),     &&op_Subtract},
        {int(OpCode::Multiply),     &&op_Multiply},
        {int(OpCode::Divide),       &&op_Divide},
        {int(OpCode::Modulo),       &&op_Modulo},
        {int(OpCode::Equal),        &&op_Equal},
        {int(OpCode::NotEqual),     &&op_NotEqual},
        {int(OpCode::Less),         &&op_Less},
        {int(OpCode::LessEqual),    &&op_LessEqual},
        {int(OpCode::Greater),      &&op_Greater},
        {int(OpCode::GreaterEqual), &&op_GreaterEqual},
        {int(OpCode::Jump),         &&op_Jump},
        {int(OpCode::JumpIfFalse),  &&op_JumpIfFalse},
        {int(OpCode::JumpIfTrue),   &&op_JumpIfTrue},
        {int(OpCode::Loop),         &&op_Loop},
        {int(OpCode::Index),        &&op_Index},
        {int(OpCode::Call),         &&op_Call},
        {int(OpCode::Return),       &&op_Return},
    });
#endif // ROXAL_THREADED_DISPATCH

    // Do the between-instructions dispatch a previous slice's yield skipped.
    // The deadline check and the RT GC yield come after an instruction but
    // BEFORE the epilogue below, so a sliced run can yield with that work
    // still to do; the resumed frame must not run another instruction first.
    //  - An event handler's or a continuation callback's Return leaves its
    //    result on the stack for processEventDispatch /
    //    processContinuationDispatch.  Resumed without them, the frame ran
    //    with the stray result on its stack (and, for a handler that
    //    interrupted a wait(), with the wait's sleep state not restored, so
    //    the wait completed early and popped it); the stack drifted down a
    //    slot per occurrence until it popped below its buffer.
    //  - An event queued since (an `emit`, a signal change) gets its dispatch
    //    turn here.  Skipped, a slice short enough to yield after every
    //    instruction never dispatched it at all.  Only a deadline-limited
    //    execution can have skipped that turn, so only it takes it here.
    // Same conditions and order as the epilogue (continuation first -- see
    // there).
    if (!isExitRequested()
        && (thread->eventHandlerJustReturned || thread->continuationCallbackReturned
            || (hasDeadline
                && thread->pendingEventCount.load(std::memory_order_acquire) != 0))) [[unlikely]] {
        if (thread->continuationCallbackReturned && !processContinuationDispatch())
            return errorReturn;
        if ((thread->eventHandlerJustReturned
             || thread->pendingEventCount.load(std::memory_order_acquire) != 0)
            && !processEventDispatch())
            return errorReturn;
        if (!thread->frames.empty())
            frame = thread->frames.end()-1;
    }

    //
    //  main dispatch loop

    // An instruction that can throw turns it into a runtimeError() itself; one
    // that reaches the catch below did not, and it means the same.  Nothing
    // above execute() may be relied on to catch it: on a host's driver thread
    // and in a node's body on a tick there is nothing, and a script's fatal
    // error must end the script, not the host's process.
    try {

    for(;;) {

        // Local alias for the Thread field so existing handler code can use the
        // same name.  The Thread field is also accessed by tryAwait* helpers.
        auto& instructionStart = thread->instructionStart;

        if (hasRuntimeError())
            return errorReturn;

        // Frame-boundary cleanup guard: the three cleanups below each fire only
        // after a frame POP (setter frames returning, a conversion method
        // returning, or a guard's owning frame unwinding).  Same direct-field-read
        // pattern as the suspension guard below: the bitwise `|` folds their
        // triggers into one predicted-not-taken branch on the common
        // no-frame-change instruction.  The guard's OR covers the necessary
        // prefix of each block's full condition -- if the guard is false, all
        // three inner conditions are provably false -- and each block re-checks
        // its own precise condition (incl. the frames.size() depth tests) inside.
        if ((unsigned)(thread->pendingSetterCount > 0)
            | (unsigned)!thread->pendingConversions.empty()
            | (unsigned)!thread->conversionInProgress.empty()) [[unlikely]] {

            // Constructor setter cleanup: after setter frames execute and return,
            // clean up their results and push the saved instance.
            // Only one nil survives after the cascading setter opReturns: each
            // returning setter's popCount loop sweeps everything between its slots
            // pointer and stackTop, which folds in the prior setter's leftover nil.
            // So we pop exactly one regardless of how many setters ran.
            if (thread->pendingSetterCount > 0
                && thread->frames.size() == thread->pendingConstructorFrameDepth) {
                pop();
                push(thread->pendingConstructorInstance);
                thread->pendingSetterCount = 0;
                thread->pendingConstructorInstance = Value::nilVal();
            }

            // Pending conversion operator cleanup: after conversion method returns,
            // complete the deferred operation (e.g. string concatenation)
            if (!thread->pendingConversions.empty()
                && thread->frames.size() == thread->pendingConversions.back().frameDepth) {
                auto pending = thread->pendingConversions.back();
                thread->pendingConversions.pop_back();
                Value converted = pop();
                // Remove receiver from recursion guard
                auto& inProgress = thread->conversionInProgress;
                for (auto it = inProgress.begin(); it != inProgress.end(); ++it) {
                    if (it->receiver.is(pending.convReceiver, false)) {
                        inProgress.erase(it);
                        break;
                    }
                }
                if (pending.kind == Thread::PendingConversion::Kind::Concat) {
                    ustring lhs = asUString(pending.savedLHS);
                    ustring rhs = isString(converted)
                        ? asUString(converted)
                        : toUnicodeString(toString(converted));
                    push(Value::stringVal(lhs + rhs));
                }
                else if (pending.kind == Thread::PendingConversion::Kind::TypeConversion) {
                    // Conversion method returned the converted value — push it
                    push(converted);
                }
            }

            // Clean up stale conversion recursion guards (for explicit TargetType(obj) calls
            // where there is no PendingConversion to trigger cleanup)
            if (!thread->conversionInProgress.empty()) {
                auto& guards = thread->conversionInProgress;
                guards.erase(
                    std::remove_if(guards.begin(), guards.end(),
                        [&](const Thread::ConversionGuard& g) {
                            return thread->frames.size() <= g.frameDepth;
                        }),
                    guards.end());
            }
        }

        // Suspension / exit guard: one consolidated test for the conditions that
        // park or terminate execution (exit, sleep, awaited future, pending
        // wait(for=), wait-suspension finalize).  The bitwise `|` (not `||`)
        // evaluates all operands with no short-circuit, so the common
        // nothing-pending path costs a single predicted-not-taken branch.  Fields
        // are read directly (no derived/cached state), so there is no
        // missed-trigger maintenance surface.  The rare cases are disambiguated
        // in priority order inside.
        if ((unsigned)(word->load()
                       & (ExecutionDomain::IntrExit | ExecutionDomain::IntrLineAbort
                          | ExecutionDomain::IntrDebugStop
                          | ExecutionDomain::IntrDebugSlowPath))
            | (unsigned)thread->threadSleep.load()
            | (unsigned)thread->awaitedFuture.isNonNil()
            | (unsigned)thread->pendingWaitFor.isNonNil()
            | thread->waitSuspension.activeBits()) [[unlikely]] {

            if (isExitRequested())
                return std::make_pair(ExecutionStatus::OK,Value::nilVal());
            // The REPL line in flight is to end (exit() raised in its
            // session, or a host interrupt).  Only the line's own thread
            // returns: the session's actors run straight through.  Its
            // frames stay put; whoever ends the line unwinds them.
            if ((word->load() & ExecutionDomain::IntrLineAbort) != 0
                && thread->kind == ThreadKind::Repl)
                return std::make_pair(ExecutionStatus::OK,Value::nilVal());

            // Debugger cooperative stop point.  Sleepers and awaiters
            // cycle through this loop top on wake (wakeAll rouses them),
            // so this single check covers them -- their sleep deadlines
            // are untouched, so release needs no save/restore.  A
            // gate-counted dataflow section finishes its bounded node
            // work first.  RT/deadline execution acknowledges and returns
            // Paused (bounded atomic work only); everything else parks.
            if ((word->load() & ExecutionDomain::IntrDebugStop) != 0
                && thread->dataflowEvalDepth == 0
                && !debugStopsDeferred
                && !thread->debugExcluded.load(std::memory_order_relaxed)) [[unlikely]] {
                if (hasDeadline || SimpleMarkSweepGC::inGCYieldSectionOnThisThread()
                    || thread->rtYieldOnGC) {
                    stopCoordinator().ackNoPark(*thread);
                    return std::make_pair(ExecutionStatus::Paused, Value::nilVal());
                }
                stopCoordinator().ackAndPark(*thread);
                goto postInstructionDispatch;   // re-evaluate sleeps/awaits after release
            }

            // Debugger statement-boundary work for breakpoints and
            // stepping -- armed via IntrDebugSlowPath; the check itself is
            // two integer compares against the frame's statement cache, and
            // a trap behaves exactly like the cooperative stop point above.
            if ((word->load() & ExecutionDomain::IntrDebugSlowPath) != 0
                && thread->dataflowEvalDepth == 0
                && !debugStopsDeferred
                && !thread->debugExcluded.load(std::memory_order_relaxed)
                && !thread->frames.empty()) [[unlikely]] {
                const bool rtSlice = hasDeadline
                    || SimpleMarkSweepGC::inGCYieldSectionOnThisThread()
                    || thread->rtYieldOnGC;
                // RT slices publish traps with atomics only (no worker
                // mutex/wake -- the worker's armed-mode poll observes them).
                if (debugStatementBoundary(*thread, frame, /*canNotify=*/!rtSlice)) {
                    if (rtSlice) {
                        stopCoordinator().ackNoPark(*thread);
                        return std::make_pair(ExecutionStatus::Paused, Value::nilVal());
                    }
                    stopCoordinator().ackAndPark(*thread);
                    goto postInstructionDispatch;
                }
            }

            // if we're 'sleeping' don't execute any instructions
            //  (we may have been woken up by an event or a spurious wakeup, in which case we'll re-block below)
            if (thread->threadSleep)
               goto postInstructionDispatch;

            // if awaiting a future, check if it resolved; otherwise keep sleeping
            if (thread->awaitedFuture.isNonNil()) {
                ObjFuture* fut = asFuture(thread->awaitedFuture);
                if (fut->future.wait_for(std::chrono::microseconds(0)) != std::future_status::ready)
                    goto postInstructionDispatch; // still pending
                thread->awaitedFuture = Value::nilVal(); // resolved, clear and proceed
            }

            // A suspended wait(for=...) is not complete until pendingWaitFor has
            // been revisited and cleared. Do not execute another opcode while that
            // handoff is still in flight, even if awaitedFuture just became ready.
            if (thread->pendingWaitFor.isNonNil())
                goto postInstructionDispatch;

            finalizeWaitSuspension();
        }


        #if defined(DEBUG_TRACE_EXECUTION)
            // output stack
            thread->outputStack();
            if (frame->ip != asFunction(asClosure(frame->closure)->function)->chunk->code.end()) {
                // and instruction
                asFunction(asClosure(frame->closure)->function)->chunk->disassembleInstruction(
                    frame->ip - asFunction(asClosure(frame->closure)->function)->chunk->code.begin());
            }
            else {
                std::cout << "          <end of chunk>" << std::endl;
                return std::make_pair(ExecutionStatus::RuntimeError,Value::nilVal());
            }
        #endif


        if (thread->frameStart) {
            // handle assignment of default param values to tail of args slots
            //  (hence, this must happen before reordering below)
            if (!frame->tailArgValues.empty()) {
                int16_t argIndex = asFunction(asClosure(frame->closure)->function)->arity - frame->tailArgValues.size();
                for(const auto& argValue : frame->tailArgValues) {
                    *(frame->slots + 1 + argIndex) = argValue;
                    argIndex++;
                }
                frame->tailArgValues.clear();
            }

            // handle re-ordering arguments on top of stack
            //  (to reorder from caller argument order to callee parameter order)
            if (!frame->reorderArgs.empty()) {

                const auto& reorder { frame->reorderArgs };
                auto argCount { reorder.size() };
                Value args[argCount];
                // pop args from stack (they're in reverse order from top)
                for(int16_t ai=argCount-1;ai>=0;ai--)
                    args[ai] = pop();
                // re-push in callee parameter order
                for(auto pi=0; pi<argCount;pi++) {
                    #ifdef DEBUG_BUILD
                    assert(reorder[pi] != -1);
                    #endif
                    push(args[reorder[pi]]);
                }

                frame->reorderArgs.clear();
            }

            // Parameter type conversion: scan funcType params and convert in-place.
            // Uses frame->callerStrict (caller's lexical strict context) because
            // argument conversion conceptually happens at the call site.
            {
                ObjFunction* func = asFunction(asClosure(frame->closure)->function);
                if (func->funcType.has_value()) {
                    auto& ft = func->funcType.value();
                    if (ft->func.has_value()) {
                        auto& params = ft->func.value().params;
                        bool strictCtx = frame->callerStrict;
                        std::vector<size_t> asyncIndices;

                        for (size_t pi = 0; pi < params.size(); ++pi) {
                            if (!params[pi].has_value() || !params[pi]->type.has_value())
                                continue;
                            if (params[pi]->variadic)
                                continue;  // skip variadic params

                            Value& slot = *(frame->slots + 1 + pi);
                            auto& paramType = params[pi]->type.value();
                            auto targetVT = builtinToValueType(paramType->builtin);

                            // Future pass-through: if promised type matches, no conversion
                            if (isFuture(slot)) {
                                if (targetVT.has_value() && isFutureAssignableTo(slot, targetVT.value()))
                                    continue;
                                // Non-matching future: try to resolve
                                auto s = slot.tryResolveFuture();
                                if (s == FutureStatus::Pending) {
                                    // Can't convert pending futures in frameStart — fall through
                                    // to let the function body handle it (or error)
                                    continue;
                                }
                                if (s == FutureStatus::Error) {
                                    runtimeError("future resolved with error");
                                    return errorReturn;
                                }
                            }

                            // Check if async (user-defined) conversion needed
                            if (needsAsyncConversion(slot, paramType, strictCtx)) {
                                asyncIndices.push_back(pi);
                                continue;
                            }

                            // Sync builtin conversion
                            if (targetVT.has_value() && slot.type() != targetVT.value()) {
                                try {
                                    slot = toType(targetVT.value(), slot, strictCtx);
                                } catch (std::runtime_error& e) {
                                    runtimeError(std::string(e.what()));
                                    return errorReturn;
                                }
                            }

                            // Sync object/actor type check (value.is(typeSpec))
                            if (!targetVT.has_value()
                                && (paramType->builtin == type::BuiltinType::Object
                                    || paramType->builtin == type::BuiltinType::Actor)
                                && paramType->obj.has_value()) {
                                auto& typeName = paramType->obj.value().name;
                                Value moduleTypeVal = func->moduleType;
                                if (!moduleTypeVal.isNil()) {
                                    auto found = asModuleType(moduleTypeVal)->vars.load(typeName);
                                    if (found.has_value()
                                        && !isCompatibleRuntimeObjectArg(slot, found.value())) {
                                        runtimeError("unable to convert " + slot.typeName()
                                                     + " to " + toUTF8StdString(typeName));
                                        return errorReturn;
                                    }
                                }
                            }
                        }

                        // Handle async conversions by setting up state and pushing first frame
                        if (!asyncIndices.empty()) {
                            auto& state = thread->pushClosureParamConversion();
                            state.targetFrameDepth = thread->frames.size();
                            state.conversionParamIndices = std::move(asyncIndices);
                            state.nextConversionIndex = 0;
                            state.funcType = ft;
                            state.moduleType = func->moduleType;

                            size_t firstIdx = state.conversionParamIndices[0];
                            Value& firstSlot = *(frame->slots + 1 + firstIdx);
                            if (!pushParamConversionFrame(firstSlot, params[firstIdx]->type.value(), strictCtx)) {
                                thread->popClosureParamConversion();
                                runtimeError("Failed to set up parameter conversion");
                                return errorReturn;
                            }
                            frame = thread->frames.end() - 1;
                        } else {
                            // No async conversions — freeze const params now
                            // (async case freezes all const params in processClosureParamConversion)
                            for (size_t pi = 0; pi < params.size(); ++pi) {
                                if (!params[pi].has_value() || !params[pi]->type.has_value())
                                    continue;
                                if (params[pi]->type.value()->isConst) {
                                    Value& slot = *(frame->slots + 1 + pi);
                                    if (isSignal(slot)) continue; // signals are never frozen
                                    slot = createFrozenSnapshot(slot);
                                }
                            }
                        }
                    }
                }
            }

        }


        // Save IP before reading the opcode so we can rewind if the
        // instruction needs to wait on an unresolved future.
        instructionStart = frame->ip;

        // Fetch the next instruction OpCode from the Chunk
        //  If it has the DoubleByteArg flag set, clear it and note the OpCode
        //  expects two bytes for its 'argument'
        singleByteArg = true; // common case
        instructionByte = readByte();
        if ((instructionByte & DoubleByteArg) == 0)
            instruction = OpCode(instructionByte);
        else {
            instruction = OpCode(instructionByte & ~DoubleByteArg);
            singleByteArg = false; // expects 2 bytes of argument
        }

        #ifdef DEBUG_BUILD
        if (opcodeProfilingEnabled.load(std::memory_order_relaxed)) {
            size_t opcodeIndex = static_cast<size_t>(instruction);
            if (opcodeIndex < opcodeProfileCounts.size())
                opcodeProfileCounts[opcodeIndex].fetch_add(1, std::memory_order_relaxed);
        }
        #endif

        thread->frameStart = false;

#if ROXAL_THREADED_DISPATCH
        // Cold opcodes dispatched from the trampoline land here and re-enter
        // the switch (`instruction` is already decoded).  On the normal
        // loop-top path this label is a fall-through no-op.
        dispatch_via_switch:
#endif
        switch(instruction) {
            case OpCode::Constant: ROX_LBL(Constant) {
                Value constant = readConstant();
                push(constant);
                break;
            }
            case OpCode::ConstTrue: ROX_LBL(ConstTrue) {
                push(Value::trueVal());
                break;
            }
            case OpCode::ConstFalse: ROX_LBL(ConstFalse) {
                push(Value::falseVal());
                break;
            }
            case OpCode::ConstInt0: ROX_LBL(ConstInt0) {
                push(Value::intVal(0));
                break;
            }
            case OpCode::ConstInt1: ROX_LBL(ConstInt1) {
                push(Value::intVal(1));
                break;
            }
            case OpCode::GetPropSignal: {
                Value& inst { peek(0) };
                ObjString* name = readString();

                {
                    auto s = tryAwaitValue(inst);
                    if (s == FutureStatus::Pending) goto postInstructionDispatch;
                    if (s == FutureStatus::Error) return errorReturn;
                }

                std::string signalName = toUTF8StdString(name->s);

                if (isObjectInstance(inst)) {
                    ObjectInstance* objInst = asObjectInstance(inst);
                    ObjObjectType* type = asObjectType(objInst->instanceType);
                    auto* prop = objInst->findProperty(name->hash);
                    if (prop) {
                        ast::Access propAccess = ast::Access::Public;
                        Value ownerT = objInst->instanceType.weakRef();
                        auto pit = type->properties.find(name->hash);
                        if (pit != type->properties.end()) {
                            propAccess = pit->second.access;
                            ownerT = pit->second.ownerType;
                        }
                        if (!isAccessAllowed(ownerT, propAccess)) {
                            runtimeError("Cannot access private member '%s'", toUTF8StdString(name->s).c_str());
                            return errorReturn;
                        }

                        Value result = prop->value;
                        if (!isSignal(result))
                            result = objInst->ensurePropertySignal(name->hash, signalName);
                        pop();
                        push(result);
                        break;
                    }

                    auto br = bindMethod(type, name);
                    if (br == BindResult::Bound) {
                        runtimeError("'changes' requires a property when using object member access.");
                        return errorReturn;
                    }
                    if (br == BindResult::Private)
                        return errorReturn;

                    runtimeError("Undefined method or property '"+toUTF8StdString(name->s)+"' for instance type '"+toUTF8StdString(type->name)+"'.");
                    return errorReturn;
                } else if (isActorInstance(inst)) {
                    ActorInstance* actorInst = asActorInstance(inst);
                    ObjObjectType* type = asObjectType(actorInst->instanceType);
                    auto* prop = actorInst->findProperty(name->hash);
                    if (prop) {
                        ast::Access propAccess = ast::Access::Public;
                        Value ownerT = actorInst->instanceType.weakRef();
                        auto pit = type->properties.find(name->hash);
                        if (pit != type->properties.end()) {
                            propAccess = pit->second.access;
                            ownerT = pit->second.ownerType;
                        }
                        if (!isAccessAllowed(ownerT, propAccess)) {
                            runtimeError("Cannot access private member '%s'", toUTF8StdString(name->s).c_str());
                            return errorReturn;
                        }

                        Value result = prop->value;
                        if (!isSignal(result))
                            result = actorInst->ensurePropertySignal(name->hash, signalName);
                        pop();
                        push(result);
                        break;
                    }

                    auto br = bindMethod(type, name);
                    if (br == BindResult::Bound) {
                        runtimeError("'changes' requires a property when using object member access.");
                        return errorReturn;
                    }
                    if (br == BindResult::Private)
                        return errorReturn;

                    // Check builtin methods (actors, vectors, matrices, etc.)
                    auto vt = inst.type();
                    auto mit = builtinMethods.find(vt);
                    if (mit != builtinMethods.end()) {
                        auto methodIt = mit->second.find(name->hash);
                        if (methodIt != mit->second.end()) {
                            runtimeError("'changes' requires a property when using object member access.");
                            return errorReturn;
                        }
                    }

                    runtimeError("Undefined method or property '"+toUTF8StdString(name->s)+"' for instance type '"+toUTF8StdString(type->name)+"'.");
                    return errorReturn;
                }

                if (inst.isNil())
                    runtimeError("Attempted member or property access on nil");
                else
                    runtimeError("Undefined method or property '"+toUTF8StdString(name->s)+
                                 "' for "+inst.typeName()+" value.");
                return errorReturn;
            }
            case OpCode::MoveProp: {
                if (isFuture(peek(0))) {
                    auto s = tryAwaitFuture(peek(0));
                    if (s == FutureStatus::Pending) goto postInstructionDispatch;
                    if (s == FutureStatus::Error) return errorReturn;
                }
                Value& inst { peek(0) };
                ObjString* name = readString();
                inst.resolveSignal();
                if (hasRuntimeError()) return errorReturn;
                VariablesMap::MonitoredValue* prop = nullptr;
                if (isObjectInstance(inst)) {
                    prop = asObjectInstance(inst)->findProperty(name->hash);
                } else if (isActorInstance(inst)) {
                    prop = asActorInstance(inst)->findProperty(name->hash);
                } else {
                    runtimeError("Cannot move property from non-object value");
                    return errorReturn;
                }
                if (!prop) {
                    runtimeError("Undefined property '"+toUTF8StdString(name->s)+"'");
                    return errorReturn;
                }
                Value value = prop->value;
                pop();
                push(value);
                prop->value = Value::nilVal();
                break;
            }
            case OpCode::GetProp: {
                Value& inst { peek(0) };
                ObjString* name = readString();

                // Resolve futures first (but NOT signals - we need to check for signal properties)
                {
                    auto s = tryAwaitFuture(inst);
                    if (s == FutureStatus::Pending) goto postInstructionDispatch;
                    if (s == FutureStatus::Error) return errorReturn;
                }

                // Check for signal properties AFTER resolving futures but BEFORE resolving signals
                if (isSignal(inst)) {
                    // Handle signal builtin properties
                    auto vt = inst.type();
                    auto pit = builtinProperties.find(vt);
                    if (pit != builtinProperties.end()) {
                        auto propIt = pit->second.find(name->hash);
                        if (propIt != pit->second.end()) {
                            const BuiltinPropertyInfo& propInfo = propIt->second;
                            Value result = (this->*(propInfo.getter))(inst);
                            pop();
                            push(result);
                            break;
                        }
                    }

                    // Handle signal builtin methods
                    auto mit = builtinMethods.find(vt);
                    if (mit != builtinMethods.end()) {
                        auto methodIt = mit->second.find(name->hash);
                        if (methodIt != mit->second.end()) {
                            const BuiltinMethodInfo& methodInfo = methodIt->second;
                            Value bm { Value::boundNativeVal(inst, methodInfo.function, methodInfo.isProc,
                                                             methodInfo.funcType, methodInfo.defaultValues,
                                                             methodInfo.declFunction) };
                            pop();
                            push(bm);
                            break;
                        }
                    }

                    runtimeError("Undefined property '"+toUTF8StdString(name->s)+"' for signal.");
                    return errorReturn;
                }

                // Now resolve signals for non-signal types
                inst.resolveSignal();
                if (hasRuntimeError())
                    return errorReturn;
                if (isEventInstance(inst)) {
                    ObjEventInstance* eventInst = asEventInstance(inst);
                    if (!eventInst->typeHandle.isAlive() || !isEventType(eventInst->typeHandle)) {
                        runtimeError("Event instance is no longer associated with a live event type.");
                        return errorReturn;
                    }

                    // Look up property directly in payload map by name hash
                    auto pit = eventInst->payload.find(name->hash);
                    if (pit != eventInst->payload.end()) {
                        Value result = pit->second;
                        // Propagate const transitively: event payload refs inherit const from event.
                        // Use constRef() (not createFrozenSnapshot) to preserve object identity
                        // for 'is' checks while still blocking mutation through const enforcement.
                        if (inst.isConst() && result.isObj() && !result.isConst()) {
                            result = result.constRef();
                        }
                        pop();
                        push(result);
                        break;
                    }

                    auto mit = builtinMethods.find(inst.type());
                    if (mit != builtinMethods.end()) {
                        auto methodIt = mit->second.find(name->hash);
                        if (methodIt != mit->second.end()) {
                            const BuiltinMethodInfo& methodInfo = methodIt->second;
                            Value bound { Value::boundNativeVal(inst, methodInfo.function, methodInfo.isProc,
                                                                methodInfo.funcType, methodInfo.defaultValues,
                                                                methodInfo.declFunction) };
                            pop();
                            push(bound);
                            break;
                        }
                    }

                    runtimeError("Undefined property '" + toUTF8StdString(name->s) + "' for event instance.");
                    return errorReturn;
                }

                if (isDict(inst)) {
                    ObjDict* dict = asDict(inst);
                    Value key { Value::objRef(name) };
                    bool hasKey = false;
                    try {
                        hasKey = dict->contains(key);
                    } catch (std::exception&) {
                        hasKey = false;
                    }
                    if (hasKey) {
                        Value result {};
                        try {
                            result = dict->at(key);
                        } catch (std::exception&) {
                            runtimeError("KeyError: key '" + toString(key) + "' not found in dict.");
                            return errorReturn;
                        }
                        // MVCC: propagate const + resolve snapshot for reference-type values
                        if (inst.isConst() && result.isObj() && !result.isConst()) {
                            auto* token = dict->control->snapshotToken;
                            if (token) {
                                result = resolveConstChild(result, token);
                                dict->cacheValue(key, result);
                            }
                        }
                        pop();
                        push(result);
                        break;
                    } else {
                        runtimeError("KeyError: key '" + toString(key) + "' not found in dict.");
                        return errorReturn;
                    }
                } else if (isObjectInstance(inst)) {
                    ObjectInstance* objInst = asObjectInstance(inst);

                    // Check if this property has a getter method
                    // Optimization: skip accessor search for properties starting with '_'
                    // (backing fields cannot have accessors)
                    if (!name->s.startsWith("_")) {
                        ustring getterName = ustring("__get_") + name->s;
                        Value getterNameValue = Value::stringVal(getterName);
                        ObjString* getterNameStr = asStringObj(getterNameValue);
                        auto getterIt = asObjectType(objInst->instanceType)->methods.find(getterNameStr->hash);
                        if (getterIt != asObjectType(objInst->instanceType)->methods.end()) {
                            // Property has a getter - invoke it instead of direct access
                            // Stack: [instance]
                            // Call __get_<property>() with instance as receiver
                            CallSpec callSpec{0}; // 0 arguments
                            if (!invoke(getterNameStr, callSpec))
                                return errorReturn;
                            frame = thread->frames.end()-1;
                            break;
                        }
                    }

                    // is it an instance property?
                    auto* prop = objInst->findProperty(name->hash);
                    if (prop) { // exists
                        Value result = prop->value;
                        // MVCC const resolution: materialize frozen clone for reference-type children
                        if (inst.isConst() && result.isObj() && !result.isConst()) {
                            auto* token = objInst->control->snapshotToken;
                            if (token)
                                result = resolveConstChild(result, token, &prop->value);
                        }
                        pop();
                        push(result);
                        break;
                    }
                    else { // no
                        // check if it is a method name
                        auto br = bindMethod(asObjectType(objInst->instanceType), name);
                        if (br == BindResult::Bound)
                            break;
                        if (br == BindResult::Private)
                            return errorReturn;

                        // check if it is a nested type on the instance's type
                        {
                            ObjObjectType* t = asObjectType(objInst->instanceType);
                            auto ntIt = t->nestedTypes.find(name->hash);
                            if (ntIt != t->nestedTypes.end()) {
                                pop();
                                push(ntIt->second.type);
                                break;
                            }
                        }

                        runtimeError("Undefined method or property '"+toUTF8StdString(name->s)+"' for instance type '"+toUTF8StdString(asObjectType(objInst->instanceType)->name)+"'.");
                        return errorReturn;
                    }
                } else if (isActorInstance(inst)) {
                    ActorInstance* actorInst = asActorInstance(inst);
                    auto* prop = actorInst->findProperty(name->hash);
                    if (prop) {
                        Value result = prop->value;
                        // MVCC const resolution
                        if (inst.isConst() && result.isObj() && !result.isConst()) {
                            auto* token = actorInst->control->snapshotToken;
                            if (token)
                                result = resolveConstChild(result, token, &prop->value);
                        }
                        pop();
                        push(result);
                        break;
                    } else {
                        auto br = bindMethod(asObjectType(actorInst->instanceType), name);
                        if (br == BindResult::Bound)
                            break;
                        if (br == BindResult::Private)
                            return errorReturn;

                        // Check builtin methods (actors, vectors, matrices, etc.)
                        auto vt = inst.type();
                        auto mit = builtinMethods.find(vt);
                        if (mit != builtinMethods.end()) {
                            auto methodIt = mit->second.find(name->hash);
                            if (methodIt != mit->second.end()) {
                                const BuiltinMethodInfo& methodInfo = methodIt->second;
                                NativeFn fn = methodInfo.function;
                                Value boundNative { Value::boundNativeVal(inst, fn, methodInfo.isProc,
                                                                          methodInfo.funcType, methodInfo.defaultValues,
                                                                          methodInfo.declFunction) };
                                pop();
                                push(boundNative);
                                break;
                            }
                        }

                        // check if it is a nested type on the actor's type
                        {
                            ObjObjectType* t = asObjectType(actorInst->instanceType);
                            auto ntIt = t->nestedTypes.find(name->hash);
                            if (ntIt != t->nestedTypes.end()) {
                                pop();
                                push(ntIt->second.type);
                                break;
                            }
                        }

                        runtimeError("Undefined method or property '"+toUTF8StdString(name->s)+"' for instance type '"+toUTF8StdString(asObjectType(actorInst->instanceType)->name)+"'.");
                        return errorReturn;
                    }

                }
                else if (isEnumType(inst)) {
                    auto enumObjType = asObjectType(inst);
                    // is it an existing enum label?
                    auto it = enumObjType->enumLabelValues.find(name->hash);
                    if (it != enumObjType->enumLabelValues.end()) { // exists
                        pop();
                        push(it->second.second);
                        break;
                    }

                    runtimeError("Undefined enum label '"+toUTF8StdString(name->s)+"' for enum type '"+toUTF8StdString(enumObjType->name)+"'.");
                    return errorReturn;
                }
                else if (isObjectType(inst)) {
                    auto objType = asObjectType(inst);
                    auto it = objType->nestedTypes.find(name->hash);
                    if (it != objType->nestedTypes.end()) {
                        pop();
                        push(it->second.type);
                        break;
                    }
                    // const properties (to const types) are accessible via the type (like static members);
                    // excludes 'const x: mutable T' since those are instance-specific
                    {
                        auto pit = objType->properties.find(name->hash);
                        if (pit != objType->properties.end() && pit->second.isConst
                            && (pit->second.type.isNil() || pit->second.type.isConst())) {
                            pop();
                            push(pit->second.initialValue);
                            break;
                        }
                    }
                    // fall through to builtin methods/properties check below
                }
                if (isModuleType(inst)) {
                    auto moduleType = asModuleType(inst);

                    auto optValue { moduleType->vars.load(name->hash) };
                    if (optValue.has_value()) {
                        Value value = optValue.value();
                        pop();
                        push(value);
                        break;
                    }
                    else {
                        runtimeError("Undefined variable '"+name->toStdString()+"'");
                        return errorReturn;
                    }
                }

                if (inst.isObj()) {
                    auto vt = inst.type();
                    // Check builtin methods
                    auto mit = builtinMethods.find(vt);
                    if (mit != builtinMethods.end()) {
                        auto it2 = mit->second.find(name->hash);
                        if (it2 != mit->second.end()) {
                            const BuiltinMethodInfo& methodInfo = it2->second;
                            // Const enforcement: reject mutating methods on const receivers
                            if (inst.isConst() && !methodInfo.noMutateSelf) {
                                runtimeError("Cannot call mutating method '%s' on const value.",
                                             toUTF8StdString(name->s).c_str());
                                return errorReturn;
                            }
                            Value bm { Value::boundNativeVal(inst, methodInfo.function, methodInfo.isProc,
                                                             methodInfo.funcType, methodInfo.defaultValues,
                                                             methodInfo.declFunction) };
                            pop();
                            push(bm);
                            break;
                        }
                    }
                    // Check builtin properties
                    auto pit = builtinProperties.find(vt);
                    if (pit != builtinProperties.end()) {
                        auto propIt = pit->second.find(name->hash);
                        if (propIt != pit->second.end()) {
                            const BuiltinPropertyInfo& propInfo = propIt->second;
                            Value result = (this->*(propInfo.getter))(inst);
                            pop();
                            push(result);
                            break;
                        }
                    }

                    // Dynamic-property hook (placed after the common builtin checks):
                    // a wrapper Obj (e.g. the qt module's QObject handle) may route an
                    // arbitrary name to native code. A thrown std::exception becomes a
                    // catchable Roxal exception, mirroring callNativeFn (~VM.cpp:987-994).
                    try {
                        Value dynOut;
                        if (inst.asObj()->tryGetDynamicProperty(inst, name->s, dynOut)) {
                            pop();
                            push(dynOut);
                            break;
                        }
                    } catch (std::exception& e) {
                        raiseException(Value::exceptionVal(Value::stringVal(toUnicodeString(e.what()))));
                        if (hasRuntimeError() || thread->deferredFatal.active) return errorReturn;
                        if (!thread->frames.empty()) frame = thread->frames.end()-1;
                        goto postInstructionDispatch;
                    }
                }

                if (inst.isNil())
                    runtimeError("Attempted member or property access on nil");
                else if (isObjectType(inst))
                    runtimeError("Undefined property '"+toUTF8StdString(name->s)+
                                 "' for type '"+toUTF8StdString(asObjectType(inst)->name)+
                                 "'. Only nested types and public const members are accessible on type values.");
                else
                    runtimeError("Undefined method or property '"+toUTF8StdString(name->s)+
                                 "' for "+inst.typeName()+" value.");
#ifdef DEBUG_BUILD
                if (inst.isObj()) {
                    emitDiagnostic(
                        "GetProp fallback objType=" +
                            std::to_string(int(objType(inst))),
                        OutputSeverity::Debug, "vm.getprop");
                }
#endif
                return errorReturn;
                break;
            }
            case OpCode::GetPropCheck: {
                Value& inst { peek(0) };
                ObjString* name = readString();

                // Resolve futures first (but NOT signals - we need to check for signal properties)
                {
                    auto s = tryAwaitFuture(inst);
                    if (s == FutureStatus::Pending) goto postInstructionDispatch;
                    if (s == FutureStatus::Error) return errorReturn;
                }

                // Check for signal properties AFTER resolving futures but BEFORE resolving signals
                if (isSignal(inst)) {
                    // Handle signal builtin properties
                    auto vt = inst.type();
                    auto pit = builtinProperties.find(vt);
                    if (pit != builtinProperties.end()) {
                        auto propIt = pit->second.find(name->hash);
                        if (propIt != pit->second.end()) {
                            const BuiltinPropertyInfo& propInfo = propIt->second;
                            Value result = (this->*(propInfo.getter))(inst);
                            pop();
                            push(result);
                            break;
                        }
                    }

                    // Handle signal builtin methods
                    auto mit = builtinMethods.find(vt);
                    if (mit != builtinMethods.end()) {
                        auto methodIt = mit->second.find(name->hash);
                        if (methodIt != mit->second.end()) {
                            const BuiltinMethodInfo& methodInfo = methodIt->second;
                            Value bm { Value::boundNativeVal(inst, methodInfo.function, methodInfo.isProc,
                                                             methodInfo.funcType, methodInfo.defaultValues,
                                                             methodInfo.declFunction) };
                            pop();
                            push(bm);
                            break;
                        }
                    }

                    runtimeError("Undefined property '"+toUTF8StdString(name->s)+"' for signal.");
                    return errorReturn;
                }

                // Now resolve signals for non-signal types
                inst.resolveSignal();
                if (hasRuntimeError())
                    return errorReturn;
                if (isEventInstance(inst)) {
                    ObjEventInstance* eventInst = asEventInstance(inst);
                    if (!eventInst->typeHandle.isAlive() || !isEventType(eventInst->typeHandle)) {
                        runtimeError("Event instance is no longer associated with a live event type.");
                        return errorReturn;
                    }

                    // Look up property directly in payload map by name hash
                    auto pit = eventInst->payload.find(name->hash);
                    if (pit != eventInst->payload.end()) {
                        Value result = pit->second;
                        // Propagate const transitively: event payload refs inherit const from event.
                        // Use constRef() (not createFrozenSnapshot) to preserve object identity
                        // for 'is' checks while still blocking mutation through const enforcement.
                        if (inst.isConst() && result.isObj() && !result.isConst()) {
                            result = result.constRef();
                        }
                        pop();
                        push(result);
                        break;
                    }

                    auto mit = builtinMethods.find(inst.type());
                    if (mit != builtinMethods.end()) {
                        auto methodIt = mit->second.find(name->hash);
                        if (methodIt != mit->second.end()) {
                            const BuiltinMethodInfo& methodInfo = methodIt->second;
                            Value bound { Value::boundNativeVal(inst, methodInfo.function, methodInfo.isProc,
                                                                methodInfo.funcType, methodInfo.defaultValues,
                                                                methodInfo.declFunction) };
                            pop();
                            push(bound);
                            break;
                        }
                    }

                    runtimeError("Undefined property '" + toUTF8StdString(name->s) + "' for event instance.");
                    return errorReturn;
                }
                if (isDict(inst)) {
                    ObjDict* dict = asDict(inst);
                    Value key { Value::objRef(name) };
                    bool hasKey = false;
                    try {
                        hasKey = dict->contains(key);
                    } catch (std::exception&) {
                        hasKey = false;
                    }
                    if (hasKey) {
                        Value result {};
                        try {
                            result = dict->at(key);
                        } catch (std::exception&) {
                            runtimeError("KeyError: key '" + toString(key) + "' not found in dict.");
                            return errorReturn;
                        }
                        // MVCC: propagate const + resolve snapshot for reference-type values
                        if (inst.isConst() && result.isObj() && !result.isConst()) {
                            auto* token = dict->control->snapshotToken;
                            if (token) {
                                result = resolveConstChild(result, token);
                                dict->cacheValue(key, result);
                            }
                        }
                        pop();
                        push(result);
                        break;
                    } else {
                        runtimeError("KeyError: key '" + toString(key) + "' not found in dict.");
                        return errorReturn;
                    }
                } else if (isObjectInstance(inst)) {
                    ObjectInstance* objInst = asObjectInstance(inst);
                    ObjObjectType* t = asObjectType(objInst->instanceType);
                    auto* prop = objInst->findProperty(name->hash);
                    if (prop) {
                        auto pit = t->properties.find(name->hash);
                        ast::Access propAccess = ast::Access::Public;
                        Value ownerT = objInst->instanceType.weakRef();
                        if (pit != t->properties.end()) {
                            propAccess = pit->second.access;
                            ownerT = pit->second.ownerType;
                        }
                        if (!isAccessAllowed(ownerT, propAccess)) {
                            runtimeError("Cannot access private member '%s'", toUTF8StdString(name->s).c_str());
                            return errorReturn;
                        }
                        {
                            Value result = prop->value;
                            // MVCC const resolution
                            if (inst.isConst() && result.isObj() && !result.isConst()) {
                                auto* token = objInst->control->snapshotToken;
                                if (token)
                                    result = resolveConstChild(result, token, &prop->value);
                            }
                            pop();
                            push(result);
                        }
                        break;
                    } else {
                        // Check if this property has a getter method
                        ustring getterName = ustring("__get_") + name->s;
                        Value getterNameValue = Value::stringVal(getterName);
                        ObjString* getterNameStr = asStringObj(getterNameValue);
                        auto getterIt = t->methods.find(getterNameStr->hash);
                        if (getterIt != t->methods.end()) {
                            // Property has a getter - invoke it instead of direct access
                            CallSpec callSpec{0}; // 0 arguments
                            if (!invoke(getterNameStr, callSpec))
                                return errorReturn;
                            frame = thread->frames.end()-1;
                            break;
                        }

                        auto br = bindMethod(t, name);
                        if (br == BindResult::Bound)
                            break;
                        if (br == BindResult::Private)
                            return errorReturn;

                        // check if it is a nested type on the instance's type
                        {
                            auto ntIt = t->nestedTypes.find(name->hash);
                            if (ntIt != t->nestedTypes.end()) {
                                pop();
                                push(ntIt->second.type);
                                break;
                            }
                        }

                        runtimeError("Undefined method or property '"+toUTF8StdString(name->s)+"' for instance type '"+toUTF8StdString(t->name)+"'.");
                        return errorReturn;
                    }
                } else if (isActorInstance(inst)) {
                    ActorInstance* actorInst = asActorInstance(inst);
                    ObjObjectType* t = asObjectType(actorInst->instanceType);
                    auto pit = t->properties.find(name->hash);
                    auto* prop = actorInst->findProperty(name->hash);
                    if (prop) {
                        ast::Access propAccess = ast::Access::Public;
                        Value ownerT = actorInst->instanceType.weakRef();
                        if (pit != t->properties.end()) {
                            propAccess = pit->second.access;
                            ownerT = pit->second.ownerType;
                        }
                        if (!isAccessAllowed(ownerT, propAccess)) {
                            runtimeError("Cannot access private member '%s'", toUTF8StdString(name->s).c_str());
                            return errorReturn;
                        }
                        {
                            Value result = prop->value;
                            // MVCC const resolution
                            if (inst.isConst() && result.isObj() && !result.isConst()) {
                                auto* token = actorInst->control->snapshotToken;
                                if (token)
                                    result = resolveConstChild(result, token, &prop->value);
                            }
                            pop();
                            push(result);
                        }
                        break;
                    } else {
                        auto br = bindMethod(t, name);
                        if (br == BindResult::Bound)
                            break;
                        if (br == BindResult::Private)
                            return errorReturn;

                        // Check builtin methods (actors, vectors, matrices, etc.)
                        auto vt = inst.type();
                        auto mit = builtinMethods.find(vt);
                        if (mit != builtinMethods.end()) {
                            auto methodIt = mit->second.find(name->hash);
                            if (methodIt != mit->second.end()) {
                                const BuiltinMethodInfo& methodInfo = methodIt->second;
                                NativeFn fn = methodInfo.function;
                                Value boundNative { Value::boundNativeVal(inst, fn, methodInfo.isProc,
                                                                          methodInfo.funcType, methodInfo.defaultValues,
                                                                          methodInfo.declFunction) };
                                pop();
                                push(boundNative);
                                break;
                            }
                        }

                        // check if it is a nested type on the actor's type
                        {
                            auto ntIt = t->nestedTypes.find(name->hash);
                            if (ntIt != t->nestedTypes.end()) {
                                pop();
                                push(ntIt->second.type);
                                break;
                            }
                        }

                        runtimeError("Undefined method or property '"+toUTF8StdString(name->s)+"' for instance type '"+toUTF8StdString(t->name)+"'.");
                        return errorReturn;
                    }

                } else if (isEnumType(inst)) {
                    auto enumObjType = asObjectType(inst);
                    auto it = enumObjType->enumLabelValues.find(name->hash);
                    if (it != enumObjType->enumLabelValues.end()) {
                        pop();
                        push(it->second.second);
                        break;
                    }

                    runtimeError("Undefined enum label '"+toUTF8StdString(name->s)+"' for enum type '"+toUTF8StdString(enumObjType->name)+"'.");
                    return errorReturn;
                } else if (isObjectType(inst)) {
                    auto objType = asObjectType(inst);
                    auto it = objType->nestedTypes.find(name->hash);
                    if (it != objType->nestedTypes.end()) {
                        if (it->second.access == ast::Access::Private &&
                            !isAccessAllowed(Value::objRef(objType).weakRef(), ast::Access::Private)) {
                            runtimeError("Cannot access private nested type '%s'", toUTF8StdString(name->s).c_str());
                            return errorReturn;
                        }
                        pop();
                        push(it->second.type);
                        break;
                    }
                    // const properties (to const types) are accessible via the type (like static members);
                    // excludes 'const x: mutable T' since those are instance-specific
                    {
                        auto pit = objType->properties.find(name->hash);
                        if (pit != objType->properties.end() && pit->second.isConst
                            && (pit->second.type.isNil() || pit->second.type.isConst())) {
                            if (pit->second.access == ast::Access::Private &&
                                !isAccessAllowed(pit->second.ownerType, ast::Access::Private)) {
                                runtimeError("Cannot access private member '%s'", toUTF8StdString(name->s).c_str());
                                return errorReturn;
                            }
                            pop();
                            push(pit->second.initialValue);
                            break;
                        }
                    }
                    // fall through to builtin methods/properties check below
                }
                if (isModuleType(inst)) {
                    auto moduleType = asModuleType(inst);

                    auto optValue { moduleType->vars.load(name->hash) };
                    if (optValue.has_value()) {
                        Value value = optValue.value();
                        pop();
                        push(value);
                        break;
                    } else {
                        runtimeError("Undefined variable '"+name->toStdString()+"'");
                        return errorReturn;
                    }
                }

                if (inst.isObj()) {
                    auto vt = inst.type();
                    // Check builtin methods
                    auto mit = builtinMethods.find(vt);
                    if (mit != builtinMethods.end()) {
                        auto it2 = mit->second.find(name->hash);
                        if (it2 != mit->second.end()) {
                            const BuiltinMethodInfo& methodInfo = it2->second;
                            // Const enforcement: reject mutating methods on const receivers
                            if (inst.isConst() && !methodInfo.noMutateSelf) {
                                runtimeError("Cannot call mutating method '%s' on const value.",
                                             toUTF8StdString(name->s).c_str());
                                return errorReturn;
                            }
                            Value bm { Value::boundNativeVal(inst, methodInfo.function, methodInfo.isProc,
                                                             methodInfo.funcType, methodInfo.defaultValues,
                                                             methodInfo.declFunction) };
                            pop();
                            push(bm);
                            break;
                        }
                    }
                    // Check builtin properties
                    auto pit = builtinProperties.find(vt);
                    if (pit != builtinProperties.end()) {
                        auto propIt = pit->second.find(name->hash);
                        if (propIt != pit->second.end()) {
                            const BuiltinPropertyInfo& propInfo = propIt->second;
                            Value result = (this->*(propInfo.getter))(inst);
                            pop();
                            push(result);
                            break;
                        }
                    }

                    // Dynamic-property hook (placed after the common builtin checks):
                    // a wrapper Obj (e.g. the qt module's QObject handle) may route an
                    // arbitrary name to native code. A thrown std::exception becomes a
                    // catchable Roxal exception, mirroring callNativeFn (~VM.cpp:987-994).
                    try {
                        Value dynOut;
                        if (inst.asObj()->tryGetDynamicProperty(inst, name->s, dynOut)) {
                            pop();
                            push(dynOut);
                            break;
                        }
                    } catch (std::exception& e) {
                        raiseException(Value::exceptionVal(Value::stringVal(toUnicodeString(e.what()))));
                        if (hasRuntimeError() || thread->deferredFatal.active) return errorReturn;
                        if (!thread->frames.empty()) frame = thread->frames.end()-1;
                        goto postInstructionDispatch;
                    }
                }

                if (inst.isNil())
                    runtimeError("Attempted member or property access on nil");
                else if (isObjectType(inst))
                    runtimeError("Undefined property '"+toUTF8StdString(name->s)+
                                 "' for type '"+toUTF8StdString(asObjectType(inst)->name)+
                                 "'. Only nested types and public const members are accessible on type values.");
                else
                    runtimeError("Undefined method or property '"+toUTF8StdString(name->s)+
                                 "' for "+inst.typeName()+" value.");
                return errorReturn;
                break;
            }
            case OpCode::SetProp: {
                // Resolve futures on receiver and assigned value
                if (isFuture(peek(1))) {
                    auto s = tryAwaitFuture(peek(1));
                    if (s == FutureStatus::Pending) goto postInstructionDispatch;
                    if (s == FutureStatus::Error) return errorReturn;
                }
                if (isFuture(peek(0))) {
                    auto s = tryAwaitFuture(peek(0));
                    if (s == FutureStatus::Pending) goto postInstructionDispatch;
                    if (s == FutureStatus::Error) return errorReturn;
                }
                Value& inst { peek(1) };
                ObjString* name = readString();

                if (inst.isConst()) {
                    runtimeError("Cannot mutate const: assignment to '%s'", toUTF8StdString(name->s).c_str());
                    return errorReturn;
                }

                if (isSignal(inst)) {
                    auto vt = inst.type();
                    auto pit = builtinProperties.find(vt);
                    if (pit != builtinProperties.end()) {
                        auto propIt = pit->second.find(name->hash);
                        if (propIt != pit->second.end()) {
                            const BuiltinPropertyInfo& propInfo = propIt->second;
                            if (!propInfo.setter) {
                                runtimeError("Cannot assign to read-only property '" + toUTF8StdString(name->s) + "'");
                                return errorReturn;
                            }
                            Value value { peek(0) };
                            if (!setBuiltinProperty(propInfo, inst, value)) {
                                // rejected: raised as a catchable exception
                                if (hasRuntimeError() || thread->deferredFatal.active) return errorReturn;
                                if (!thread->frames.empty()) frame = thread->frames.end()-1;
                                goto postInstructionDispatch;
                            }
                            popN(2);
                            push(value);
                            break;
                        }
                    }

                    runtimeError("Undefined property '"+toUTF8StdString(name->s)+"' for signal.");
                    return errorReturn;
                }

                if (isEventInstance(inst)) {
                    runtimeError("Cannot assign to property '" + toUTF8StdString(name->s) + "' of event instance.");
                    return errorReturn;
                }

                {
                    auto s = tryAwaitValue(inst);
                    if (s == FutureStatus::Pending) goto postInstructionDispatch;
                    if (s == FutureStatus::Error) return errorReturn;
                }
                if (isDict(inst)) {
                    ObjDict* dict = asDict(inst);
                    Value value { peek(0) };
                    Value key { Value::objRef(name) };
                    dict->store(key, value);
                    popN(2);
                    push(value);
                    break;
                } else if (isObjectInstance(inst)) {
                    ObjectInstance* objInst = asObjectInstance(inst);
                    ObjObjectType* t = asObjectType(objInst->instanceType);

                    // Check if this property has a setter method
                    // Optimization: skip accessor search for properties starting with '_'
                    // (backing fields cannot have accessors)
                    if (!name->s.startsWith("_")) {
                        ustring setterName = ustring("__set_") + name->s;
                        Value setterNameValue = Value::stringVal(setterName);
                        ObjString* setterNameStr = asStringObj(setterNameValue);
                        auto setterIt = t->methods.find(setterNameStr->hash);
                        if (setterIt != t->methods.end()) {
                            // Property has a setter - invoke it instead of direct assignment
                            // Stack: [instance, value]
                            // Call __set_<property>(value) with instance as receiver and value as arg
                            CallSpec callSpec{1}; // 1 argument
                            if (!invoke(setterNameStr, callSpec))
                                return errorReturn;
                            frame = thread->frames.end()-1;
                            break;
                        }
                    }

                    const auto& properties { t->properties };
                    auto propertyIt = properties.find(name->hash);
                    if (propertyIt != properties.end() && propertyIt->second.isConst) {
                        runtimeError("Cannot assign to constant '" + toUTF8StdString(name->s) + "' of object type '" + toUTF8StdString(t->name) + "'");
                        return errorReturn;
                    }
                    Value value { peek(0) };

                    {
                        bool strictConv = asFunction(asClosure(frame->closure)->function)->strict;
                        // if type object specified the property type in the declaration,
                        //  convert the value to that type (if possible)
                        if (propertyIt != properties.end()) {
                            const auto& prop { propertyIt->second };
                            if (!prop.type.isNil() && isTypeSpec(prop.type)) {
                                ObjTypeSpec* typeSpec = asTypeSpec(prop.type);
                                if (typeSpec->typeValue != ValueType::Nil)
                                    try {
                                        value = toType(prop.type, value, strictConv);
                                    } catch(std::exception& e) {
                                        runtimeError(e.what());
                                        return errorReturn;
                                    }
                            }
                        }
                    }


                    // Clone vector/matrix/tensor for by-value semantics
                    objInst->assignProperty(name->hash, cloneIfValueSemantics(value));
                    popN(2); // pop original value & instance
                    push(value); // value (possibly converted)
                    break;
                } else if (isActorInstance(inst)) {
                    ActorInstance* actorInst = asActorInstance(inst);
                    ObjObjectType* tA = asObjectType(actorInst->instanceType);
                    const auto& properties { tA->properties };
                    auto propertyIt = properties.find(name->hash);
                    if (propertyIt != properties.end() && propertyIt->second.isConst) {
                        runtimeError("Cannot assign to constant '" + toUTF8StdString(name->s) + "' of actor type '" + toUTF8StdString(tA->name) + "'");
                        return errorReturn;
                    }
                    Value value { peek(0) };

                    {
                        bool strictConv = asFunction(asClosure(frame->closure)->function)->strict;
                        if (propertyIt != properties.end()) {
                            const auto& prop { propertyIt->second };
                            if (!prop.type.isNil() && isTypeSpec(prop.type)) {
                                ObjTypeSpec* typeSpec = asTypeSpec(prop.type);
                                if (typeSpec->typeValue != ValueType::Nil)
                                    try {
                                        value = toType(prop.type, value, strictConv);
                                    } catch(std::exception& e) {
                                        runtimeError(e.what());
                                        return errorReturn;
                                    }
                            }
                        }
                    }

                    // Clone vector/matrix/tensor for by-value semantics
                    actorInst->assignProperty(name->hash, cloneIfValueSemantics(value));
                    popN(2);
                    push(value);
                    break;
                } else if (isModuleType(inst)) {
                    auto moduleType = asModuleType(inst);

                    if (moduleType->constVars.find(name->hash) != moduleType->constVars.end()) {
                        runtimeError("Cannot assign to module constant '" + toUTF8StdString(name->s) + "'");
                        return errorReturn;
                    }

                    auto& vars { moduleType->vars };

                    // TODO: consider if we should allow setting module vars from another module
                    //  (maybe only if !strict?)

                    if (vars.exists(name->hash)) {
                        Value value { peek(0) };

                        // Clone vector/matrix/tensor for by-value semantics
                        vars.store(name->hash, name->s, cloneIfValueSemantics(value), /*overwrite=*/true);
                        popN(2); // pop original value & instance
                        push(value); // value (possibly converted)
                    }
                    else {
                        runtimeError("Declaring new module variables in another module ('"+toUTF8StdString(moduleType->name)+"') is not allowed.");
                        return errorReturn;
                    }
                    break;
                }

                // Dynamic-property set hook (after the common branches): a wrapper
                // Obj (e.g. the qt module's QObject handle) may route an arbitrary
                // name to native code. A thrown std::exception becomes a catchable
                // Roxal exception, mirroring callNativeFn (~VM.cpp:987-994).
                if (inst.isObj()) {
                    Value setVal = peek(0);
                    try {
                        if (inst.asObj()->trySetDynamicProperty(name->s, setVal)) {
                            popN(2);
                            push(setVal);
                            break;
                        }
                    } catch (std::exception& e) {
                        raiseException(Value::exceptionVal(Value::stringVal(toUnicodeString(e.what()))));
                        if (hasRuntimeError() || thread->deferredFatal.active) return errorReturn;
                        if (!thread->frames.empty()) frame = thread->frames.end()-1;
                        goto postInstructionDispatch;
                    }
                }
                runtimeError("Only object, actor, and dictionary instances have properties (string keys only).");
                return errorReturn;
                break;
            }
            case OpCode::SetPropCheck: {
                // Resolve futures on receiver and assigned value
                if (isFuture(peek(1))) {
                    auto s = tryAwaitFuture(peek(1));
                    if (s == FutureStatus::Pending) goto postInstructionDispatch;
                    if (s == FutureStatus::Error) return errorReturn;
                }
                if (isFuture(peek(0))) {
                    auto s = tryAwaitFuture(peek(0));
                    if (s == FutureStatus::Pending) goto postInstructionDispatch;
                    if (s == FutureStatus::Error) return errorReturn;
                }
                Value& inst { peek(1) };
                ObjString* name = readString();

                if (inst.isConst()) {
                    runtimeError("Cannot mutate const: assignment to '%s'", toUTF8StdString(name->s).c_str());
                    return errorReturn;
                }

                if (isSignal(inst)) {
                    auto vt = inst.type();
                    auto pit = builtinProperties.find(vt);
                    if (pit != builtinProperties.end()) {
                        auto propIt = pit->second.find(name->hash);
                        if (propIt != pit->second.end()) {
                            const BuiltinPropertyInfo& propInfo = propIt->second;
                            if (!propInfo.setter) {
                                runtimeError("Cannot assign to read-only property '" + toUTF8StdString(name->s) + "'");
                                return errorReturn;
                            }
                            Value value { peek(0) };
                            if (!setBuiltinProperty(propInfo, inst, value)) {
                                // rejected: raised as a catchable exception
                                if (hasRuntimeError() || thread->deferredFatal.active) return errorReturn;
                                if (!thread->frames.empty()) frame = thread->frames.end()-1;
                                goto postInstructionDispatch;
                            }
                            popN(2);
                            push(value);
                            break;
                        }
                    }

                    runtimeError("Undefined property '"+toUTF8StdString(name->s)+"' for signal.");
                    return errorReturn;
                }

                {
                    auto s = tryAwaitValue(inst);
                    if (s == FutureStatus::Pending) goto postInstructionDispatch;
                    if (s == FutureStatus::Error) return errorReturn;
                }
                if (isEventInstance(inst)) {
                    runtimeError("Cannot assign to property '" + toUTF8StdString(name->s) + "' of event instance.");
                    return errorReturn;
                }
                if (isDict(inst)) {
                    ObjDict* dict = asDict(inst);

                    Value value { peek(0) };

                    dict->store(Value::objRef(name), value);
                    popN(2);
                    push(value);
                    break;
                } else if (isObjectInstance(inst)) {
                    ObjectInstance* objInst = asObjectInstance(inst);
                    ObjObjectType* t = asObjectType(objInst->instanceType);

                    // Check if this property has a setter method
                    ustring setterName = ustring("__set_") + name->s;
                    Value setterNameValue = Value::stringVal(setterName);
                    ObjString* setterNameStr = asStringObj(setterNameValue);
                    auto setterIt = t->methods.find(setterNameStr->hash);
                    if (setterIt != t->methods.end()) {
                        // Property has a setter - invoke it instead of direct assignment
                        // Stack: [instance, value]
                        // Call __set_<property>(value) with instance as receiver and value as arg
                        CallSpec callSpec{1}; // 1 argument
                        if (!invoke(setterNameStr, callSpec))
                            return errorReturn;
                        frame = thread->frames.end()-1;
                        break;
                    }

                    const auto& properties { t->properties };
                    auto propertyIt = properties.find(name->hash);
                    if (propertyIt != properties.end() && propertyIt->second.isConst) {
                        runtimeError("Cannot assign to constant '" + toUTF8StdString(name->s) + "' of object type '" + toUTF8StdString(t->name) + "'");
                        return errorReturn;
                    }

                    Value value { peek(0) };

                    {
                        bool strictConv = asFunction(asClosure(frame->closure)->function)->strict;
                        if (propertyIt != properties.end()) {
                            const auto& prop { propertyIt->second };
                            if (!prop.type.isNil() && isTypeSpec(prop.type)) {
                                ObjTypeSpec* typeSpec = asTypeSpec(prop.type);
                                if (typeSpec->typeValue != ValueType::Nil)
                                    try {
                                        value = toType(prop.type, value, strictConv);
                                    } catch(std::exception& e) {
                                        runtimeError(e.what());
                                        return errorReturn;
                                    }
                            }
                        }
                    }

                    auto pit = propertyIt;
                    ast::Access propAccess = ast::Access::Public;
                    Value ownerT = objInst->instanceType.weakRef();
                    if (pit != t->properties.end()) {
                        propAccess = pit->second.access;
                        ownerT = pit->second.ownerType;
                    }
                    if (!isAccessAllowed(ownerT, propAccess)) {
                        runtimeError("Cannot access private member '%s'", toUTF8StdString(name->s).c_str());
                        return errorReturn;
                    }

                    // Clone vector/matrix/tensor for by-value semantics
                    objInst->assignProperty(name->hash, cloneIfValueSemantics(value));
                    popN(2);
                    push(value);
                    break;
                } else if (isActorInstance(inst)) {
                    ActorInstance* actorInst = asActorInstance(inst);
                    ObjObjectType* tA = asObjectType(actorInst->instanceType);
                    const auto& properties { tA->properties };
                    auto propertyIt = properties.find(name->hash);
                    if (propertyIt != properties.end() && propertyIt->second.isConst) {
                        runtimeError("Cannot assign to constant '" + toUTF8StdString(name->s) + "' of actor type '" + toUTF8StdString(tA->name) + "'");
                        return errorReturn;
                    }

                    Value value { peek(0) };

                    {
                        bool strictConv = asFunction(asClosure(frame->closure)->function)->strict;
                        if (propertyIt != properties.end()) {
                            const auto& prop { propertyIt->second };
                            if (!prop.type.isNil() && isTypeSpec(prop.type)) {
                                ObjTypeSpec* typeSpec = asTypeSpec(prop.type);
                                if (typeSpec->typeValue != ValueType::Nil)
                                    try {
                                        value = toType(prop.type, value, strictConv);
                                    } catch(std::exception& e) {
                                        runtimeError(e.what());
                                        return errorReturn;
                                    }
                            }
                        }
                    }

                    auto pit = propertyIt;
                    ast::Access propAccess = ast::Access::Public;
                    Value ownerT = actorInst->instanceType.weakRef();
                    if (pit != tA->properties.end()) {
                        propAccess = pit->second.access;
                        ownerT = pit->second.ownerType;
                    }
                    if (!isAccessAllowed(ownerT, propAccess)) {
                        runtimeError("Cannot access private member '%s'", toUTF8StdString(name->s).c_str());
                        return errorReturn;
                    }

                    // Clone vector/matrix/tensor for by-value semantics
                    actorInst->assignProperty(name->hash, cloneIfValueSemantics(value));
                    popN(2);
                    push(value);
                    break;
                } else if (isModuleType(inst)) {
                    auto moduleType = asModuleType(inst);

                    if (moduleType->constVars.find(name->hash) != moduleType->constVars.end()) {
                        runtimeError("Cannot assign to module constant '" + toUTF8StdString(name->s) + "'");
                        return errorReturn;
                    }

                    auto& vars { moduleType->vars };

                    if (vars.exists(name->hash)) {
                        Value value { peek(0) };

                        // Clone vector/matrix/tensor for by-value semantics
                        vars.store(name->hash, name->s, cloneIfValueSemantics(value), /*overwrite=*/true);
                        popN(2);
                        push(value);
                    } else {
                        runtimeError("Declaring new module variables in another module ('"+toUTF8StdString(moduleType->name)+"') is not allowed.");
                        return errorReturn;
                    }
                    break;
                }

                // Dynamic-property set hook (after the common branches): a wrapper
                // Obj (e.g. the qt module's QObject handle) may route an arbitrary
                // name to native code. A thrown std::exception becomes a catchable
                // Roxal exception, mirroring callNativeFn (~VM.cpp:987-994).
                if (inst.isObj()) {
                    Value setVal = peek(0);
                    try {
                        if (inst.asObj()->trySetDynamicProperty(name->s, setVal)) {
                            popN(2);
                            push(setVal);
                            break;
                        }
                    } catch (std::exception& e) {
                        raiseException(Value::exceptionVal(Value::stringVal(toUnicodeString(e.what()))));
                        if (hasRuntimeError() || thread->deferredFatal.active) return errorReturn;
                        if (!thread->frames.empty()) frame = thread->frames.end()-1;
                        goto postInstructionDispatch;
                    }
                }
                runtimeError("Only object, actor, and dictionary instances have properties (string keys only).");
                return errorReturn;
                break;
            }
            case OpCode::GetSuper: {
                ObjString* name = readString();
                #ifdef DEBUG_BUILD
                if (!isTypeSpec(peek(0)) && !isObjectType(peek(0)))
                    throw std::runtime_error("super doesn't reference an object or actor type.");
                #endif

                ObjObjectType* superType = asObjectType(pop());
                auto br = bindMethod(superType,name);
                if (br != BindResult::Bound)
                    return std::make_pair(ExecutionStatus::RuntimeError,Value::nilVal());

                break;
            }
            case OpCode::Equal: ROX_LBL(Equal) {
                // fast path: plain int/real comparison
                {
                    Value& fa = peek(1);
                    const Value& fb = peek(0);
                    if (fa.isInt() && fb.isInt()) {
                        fa = Value(fa.asIntUnchecked() == fb.asIntUnchecked());
                        pop();
                        break;
                    }
                    if ((fa.isInt() || fa.isReal()) && (fb.isInt() || fb.isReal())) {
                        const double fav = fa.isInt() ? double(fa.asIntUnchecked()) : fa.asRealUnchecked();
                        const double fbv = fb.isInt() ? double(fb.asIntUnchecked()) : fb.asRealUnchecked();
                        fa = Value(fav == fbv);
                        pop();
                        break;
                    }
                }
                if (tryAwaitFutures(peek(0), peek(1)) != FutureStatus::Resolved)
                    goto postInstructionDispatch;

                if (tryDispatchBinaryOperator(opHashEq)) {
                    frame = thread->frames.end() - 1;
                    break;
                }

                try {
                    binaryOp([&](Value a, Value b) -> Value { return equal(a, b, frame->strict); });
                } catch (std::exception& e) {
                    runtimeError(e.what());
                    return errorReturn;
                }
                break;
            }
            case OpCode::Is: {
                // Futures only — a signal operand is NOT sampled: 'is' asks a
                // wiring-level question (signal identity / type), so
                // 's1 is s2' compares the signals themselves and 'sig is nil'
                // is false for a live signal.
                if (tryAwaitFutures(peek(0), peek(1)) != FutureStatus::Resolved)
                    goto postInstructionDispatch;
                Value b = pop();
                Value a = pop();
                push(Value::boolVal(a.is(b, frame->strict)));
                break;
            }
            case OpCode::In: {
                // Membership logic lives in roxal::in (Value.cpp) so a signal
                // operand lifts into a derived bool signal like other binary
                // operators (futures resolved here; signals preserved).
                if (tryAwaitFutures(peek(0), peek(1)) != FutureStatus::Resolved)
                    goto postInstructionDispatch;
                Value container = pop();
                Value needle = pop();
                try {
                    push(roxal::in(needle, container, frame->strict));
                } catch (std::exception& e) {
                    runtimeError(e.what());
                    return errorReturn;
                }
                break;
            }
            case OpCode::Greater: ROX_LBL(Greater) {
                // fast path: plain int/real comparison
                {
                    Value& fa = peek(1);
                    const Value& fb = peek(0);
                    if (fa.isInt() && fb.isInt()) {
                        fa = Value(fa.asIntUnchecked() > fb.asIntUnchecked());
                        pop();
                        break;
                    }
                    if ((fa.isInt() || fa.isReal()) && (fb.isInt() || fb.isReal())) {
                        const double fav = fa.isInt() ? double(fa.asIntUnchecked()) : fa.asRealUnchecked();
                        const double fbv = fb.isInt() ? double(fb.asIntUnchecked()) : fb.asRealUnchecked();
                        fa = Value(fav > fbv);
                        pop();
                        break;
                    }
                }
                if (tryAwaitFutures(peek(0), peek(1)) != FutureStatus::Resolved)
                    goto postInstructionDispatch;

                if (tryDispatchBinaryOperator(opHashGt)) {
                    frame = thread->frames.end() - 1;
                    break;
                }

                try {
                    binaryOp([](Value a, Value b) -> Value { return greater(a,b); });
                } catch (std::exception& e) {
                    runtimeError(e.what());
                    return errorReturn;
                }
                break;
            }
            case OpCode::Less: ROX_LBL(Less) {
                // fast path: plain int/real comparison
                {
                    Value& fa = peek(1);
                    const Value& fb = peek(0);
                    if (fa.isInt() && fb.isInt()) {
                        fa = Value(fa.asIntUnchecked() < fb.asIntUnchecked());
                        pop();
                        break;
                    }
                    if ((fa.isInt() || fa.isReal()) && (fb.isInt() || fb.isReal())) {
                        const double fav = fa.isInt() ? double(fa.asIntUnchecked()) : fa.asRealUnchecked();
                        const double fbv = fb.isInt() ? double(fb.asIntUnchecked()) : fb.asRealUnchecked();
                        fa = Value(fav < fbv);
                        pop();
                        break;
                    }
                }
                if (tryAwaitFutures(peek(0), peek(1)) != FutureStatus::Resolved)
                    goto postInstructionDispatch;

                if (tryDispatchBinaryOperator(opHashLt)) {
                    frame = thread->frames.end() - 1;
                    break;
                }

                try {
                    binaryOp([](Value a, Value b) -> Value { return less(a,b); });
                } catch (std::exception& e) {
                    runtimeError(e.what());
                    return errorReturn;
                }
                break;
            }
            case OpCode::GreaterEqual: ROX_LBL(GreaterEqual) {
                // fast path: plain int/real comparison
                {
                    Value& fa = peek(1);
                    const Value& fb = peek(0);
                    if (fa.isInt() && fb.isInt()) {
                        fa = Value(fa.asIntUnchecked() >= fb.asIntUnchecked());
                        pop();
                        break;
                    }
                    if ((fa.isInt() || fa.isReal()) && (fb.isInt() || fb.isReal())) {
                        const double fav = fa.isInt() ? double(fa.asIntUnchecked()) : fa.asRealUnchecked();
                        const double fbv = fb.isInt() ? double(fb.asIntUnchecked()) : fb.asRealUnchecked();
                        fa = Value(fav >= fbv);
                        pop();
                        break;
                    }
                }
                if (tryAwaitFutures(peek(0), peek(1)) != FutureStatus::Resolved)
                    goto postInstructionDispatch;

                if (tryDispatchBinaryOperator(opHashGe)) {
                    frame = thread->frames.end() - 1;
                    break;
                }

                try {
                    binaryOp([](Value a, Value b) -> Value { return greaterEqual(a,b); });
                } catch (std::exception& e) {
                    runtimeError(e.what());
                    return errorReturn;
                }
                break;
            }
            case OpCode::LessEqual: ROX_LBL(LessEqual) {
                // fast path: plain int/real comparison
                {
                    Value& fa = peek(1);
                    const Value& fb = peek(0);
                    if (fa.isInt() && fb.isInt()) {
                        fa = Value(fa.asIntUnchecked() <= fb.asIntUnchecked());
                        pop();
                        break;
                    }
                    if ((fa.isInt() || fa.isReal()) && (fb.isInt() || fb.isReal())) {
                        const double fav = fa.isInt() ? double(fa.asIntUnchecked()) : fa.asRealUnchecked();
                        const double fbv = fb.isInt() ? double(fb.asIntUnchecked()) : fb.asRealUnchecked();
                        fa = Value(fav <= fbv);
                        pop();
                        break;
                    }
                }
                if (tryAwaitFutures(peek(0), peek(1)) != FutureStatus::Resolved)
                    goto postInstructionDispatch;

                if (tryDispatchBinaryOperator(opHashLe)) {
                    frame = thread->frames.end() - 1;
                    break;
                }

                try {
                    binaryOp([](Value a, Value b) -> Value { return lessEqual(a,b); });
                } catch (std::exception& e) {
                    runtimeError(e.what());
                    return errorReturn;
                }
                break;
            }
            case OpCode::NotEqual: ROX_LBL(NotEqual) {
                // fast path: plain int/real comparison
                {
                    Value& fa = peek(1);
                    const Value& fb = peek(0);
                    if (fa.isInt() && fb.isInt()) {
                        fa = Value(fa.asIntUnchecked() != fb.asIntUnchecked());
                        pop();
                        break;
                    }
                    if ((fa.isInt() || fa.isReal()) && (fb.isInt() || fb.isReal())) {
                        const double fav = fa.isInt() ? double(fa.asIntUnchecked()) : fa.asRealUnchecked();
                        const double fbv = fb.isInt() ? double(fb.asIntUnchecked()) : fb.asRealUnchecked();
                        fa = Value(fav != fbv);
                        pop();
                        break;
                    }
                }
                if (tryAwaitFutures(peek(0), peek(1)) != FutureStatus::Resolved)
                    goto postInstructionDispatch;

                if (tryDispatchBinaryOperator(opHashNe)) {
                    frame = thread->frames.end() - 1;
                    break;
                }

                try {
                    binaryOp([&](Value a, Value b) -> Value { return notEqual(a, b, frame->strict); });
                } catch (std::exception& e) {
                    runtimeError(e.what());
                    return errorReturn;
                }
                break;
            }
            case OpCode::Add: ROX_LBL(Add) {
                // fast path: plain int/real arithmetic — skips the future check,
                // operator-hash dispatch and generic binaryOp Value churn
                {
                    Value& fa = peek(1);
                    const Value& fb = peek(0);
                    if (fa.isInt() && fb.isInt()) {
                        fa = Value::intVal(fa.asIntUnchecked() + fb.asIntUnchecked());
                        pop();
                        break;
                    }
                    if ((fa.isInt() || fa.isReal()) && (fb.isInt() || fb.isReal())) {
                        const double fav = fa.isInt() ? double(fa.asIntUnchecked()) : fa.asRealUnchecked();
                        const double fbv = fb.isInt() ? double(fb.asIntUnchecked()) : fb.asRealUnchecked();
                        fa = Value::realVal(fav + fbv);
                        pop();
                        break;
                    }
                    if (tensorScalarInPlaceFast(fa, fb, TensorEwFast::Add)) {
                        pop();
                        break;
                    }
                }
                if (tryAwaitFutures(peek(0), peek(1)) != FutureStatus::Resolved)
                    goto postInstructionDispatch;

                // String concatenation takes priority when LHS is a string
                // (string behaves as if it has a built-in operator+).
                // Concatenation is rendering, not arithmetic, so a signal RHS
                // is SAMPLED here rather than lifted — matching interpolation
                // ("x={sig}"), which stringifies eagerly.  To build a live
                // string signal, name the computation in a func.
                // (A signal LHS stays arithmetic and lifts: 'intsig + "x"'
                // fails per tick exactly as the scalar '1 + "2"' does.)
                if (isString(peek(1))) {
                    // Check for @implicit operator string() on RHS before falling to concatenate()
                    if (!isString(peek(0)) && (isObjectInstance(peek(0)) || isActorInstance(peek(0)))) {
                        Value rhs = pop();
                        Value lhs = pop();
                        auto outcome = tryConvertValue(rhs, Value::typeVal(ValueType::String),
                                                       false, /*implicitCall=*/true,
                                                       Thread::PendingConversion::Kind::Concat, lhs);
                        if (outcome.result == ConversionResult::NeedsAsyncFrame) {
                            frame = thread->frames.end() - 1;
                            break;
                        }
                        if (outcome.result == ConversionResult::ConvertedSync) {
                            push(Value::stringVal(asUString(lhs) + (isString(outcome.convertedValue)
                                ? asUString(outcome.convertedValue)
                                : toUnicodeString(toString(outcome.convertedValue)))));
                            break;
                        }
                        // No conversion — push back and fall through to concatenate()
                        push(lhs);
                        push(rhs);
                    }
                    concatenate();
                } else {
                    if (tryDispatchBinaryOperator(opHashAdd)) {
                        frame = thread->frames.end() - 1;
                        break;
                    }
                    try {
                        binaryOp([](Value l, Value r) -> Value { return add(l, r); });
                    } catch (std::exception& e) {
                        runtimeError(e.what());
                        return errorReturn;
                    }
                }
                break;
            }
            case OpCode::ToStringPart: {
                // Convert top-of-stack to a string, for one part of an interpolated
                // string.  This exists separately from Concat because of one case:
                // a user object with an @implicit operator string() whose conversion
                // needs its own call frame.  That has to suspend, and suspending is
                // only tractable while the value is alone on top of the stack -- a
                // fused Concat could not reach a mid-stack operand to convert it.
                // Splitting it out lets us reuse the existing
                // PendingConversion::Kind::Concat completion handler unchanged.
                if (tryAwaitFuture(peek(0)) != FutureStatus::Resolved)
                    goto postInstructionDispatch;

                if (isString(peek(0)))
                    break;   // already a string: nothing to do

                if (isObjectInstance(peek(0)) || isActorInstance(peek(0))) {
                    Value v = pop();
                    // savedLHS = "" makes the completion handler push exactly the
                    // converted value, since it pushes savedLHS + converted.
                    auto outcome = tryConvertValue(v, Value::typeVal(ValueType::String),
                                                   false, /*implicitCall=*/true,
                                                   Thread::PendingConversion::Kind::Concat,
                                                   Value::stringVal(ustring()));
                    if (outcome.result == ConversionResult::NeedsAsyncFrame) {
                        frame = thread->frames.end() - 1;
                        break;
                    }
                    if (outcome.result == ConversionResult::ConvertedSync) {
                        push(isString(outcome.convertedValue)
                                ? outcome.convertedValue
                                : Value::stringVal(toUnicodeString(toString(outcome.convertedValue))));
                        break;
                    }
                    push(v);   // no conversion operator — fall through to toString()
                }

                {
                    Value v = pop();
                    push(Value::stringVal(toUnicodeString(toString(v))));
                }
                break;
            }
            case OpCode::Concat: {
                // Join N parts of an interpolated string in one allocation.  Every
                // operand is already a string (ToStringPart guarantees it), so there
                // is no conversion, no future and no suspension to handle here.
                int n = readByte();
                int32_t total = 0;
                for(int i=0; i<n; i++)
                    total += asUString(peek(i)).length();

                ustring out(total, 0, 0);              // preallocate, length 0
                for(int i=n-1; i>=0; i--)              // deepest operand is leftmost
                    out.append(asUString(peek(i)));

                // build the result before popping, so the operands stay rooted
                // across the allocation
                Value result = Value::stringVal(out);
                popN(n);
                push(result);
                break;
            }
            case OpCode::Subtract: ROX_LBL(Subtract) {
                // fast path: plain int/real arithmetic — skips the future check,
                // operator-hash dispatch and generic binaryOp Value churn
                {
                    Value& fa = peek(1);
                    const Value& fb = peek(0);
                    if (fa.isInt() && fb.isInt()) {
                        fa = Value::intVal(fa.asIntUnchecked() - fb.asIntUnchecked());
                        pop();
                        break;
                    }
                    if ((fa.isInt() || fa.isReal()) && (fb.isInt() || fb.isReal())) {
                        const double fav = fa.isInt() ? double(fa.asIntUnchecked()) : fa.asRealUnchecked();
                        const double fbv = fb.isInt() ? double(fb.asIntUnchecked()) : fb.asRealUnchecked();
                        fa = Value::realVal(fav - fbv);
                        pop();
                        break;
                    }
                    if (tensorScalarInPlaceFast(fa, fb, TensorEwFast::Sub)) {
                        pop();
                        break;
                    }
                }
                if (tryAwaitFutures(peek(0), peek(1)) != FutureStatus::Resolved)
                    goto postInstructionDispatch;

                if (tryDispatchBinaryOperator(opHashSub)) {
                    frame = thread->frames.end() - 1;
                    break;
                }

                try {
                    binaryOp([](Value l, Value r) -> Value { return subtract(l, r); });
                } catch (std::exception& e) {
                    runtimeError(e.what());
                    return errorReturn;
                }
                break;
            }
            case OpCode::Multiply: ROX_LBL(Multiply) {
                // fast path: plain int/real arithmetic — skips the future check,
                // operator-hash dispatch and generic binaryOp Value churn
                {
                    Value& fa = peek(1);
                    const Value& fb = peek(0);
                    if (fa.isInt() && fb.isInt()) {
                        fa = Value::intVal(fa.asIntUnchecked() * fb.asIntUnchecked());
                        pop();
                        break;
                    }
                    if ((fa.isInt() || fa.isReal()) && (fb.isInt() || fb.isReal())) {
                        const double fav = fa.isInt() ? double(fa.asIntUnchecked()) : fa.asRealUnchecked();
                        const double fbv = fb.isInt() ? double(fb.asIntUnchecked()) : fb.asRealUnchecked();
                        fa = Value::realVal(fav * fbv);
                        pop();
                        break;
                    }
                    if (tensorScalarInPlaceFast(fa, fb, TensorEwFast::Mul)) {
                        pop();
                        break;
                    }
                }
                if (tryAwaitFutures(peek(0), peek(1)) != FutureStatus::Resolved)
                    goto postInstructionDispatch;

                if (tryDispatchBinaryOperator(opHashMul)) {
                    frame = thread->frames.end() - 1;
                    break;
                }

                try {
                    binaryOp([](Value l, Value r) -> Value { return multiply(l, r); });
                } catch (std::exception& e) {
                    runtimeError(e.what());
                    return errorReturn;
                }
                break;
            }
            case OpCode::Divide: ROX_LBL(Divide) {
                {
                    Value& fa = peek(1);
                    const Value& fb = peek(0);
                    if (tensorScalarInPlaceFast(fa, fb, TensorEwFast::Div)) {
                        pop();
                        break;
                    }
                }
                if (tryAwaitFutures(peek(0), peek(1)) != FutureStatus::Resolved)
                    goto postInstructionDispatch;

                if (tryDispatchBinaryOperator(opHashDiv)) {
                    frame = thread->frames.end() - 1;
                    break;
                }

                try {
                    binaryOp([](Value l, Value r) -> Value { return divide(l, r); });
                } catch (ZeroDivisionError& e) {
                    // Division by zero is a catchable Roxal exception, not a
                    // fatal error: user code may try/except ZeroDivisionError.
                    if (handleZeroDivision(e.what())) return errorReturn;
                    goto postInstructionDispatch;
                } catch (std::exception& e) {
                    runtimeError(e.what());
                    return errorReturn;
                }
                break;
            }
            case OpCode::Negate: {
                Value& operand { peek(0) };
                if (tryAwaitFuture(operand) != FutureStatus::Resolved)
                    goto postInstructionDispatch;

                if (tryDispatchUnaryOperator(opHashNeg)) {
                    frame = thread->frames.end() - 1;
                    break;
                }

                try {
                    push(negate(pop()));
                } catch (std::exception& e) {
                    runtimeError(e.what());
                    return errorReturn;
                }
                break;
            }
            case OpCode::Modulo: ROX_LBL(Modulo) {
                {
                    Value& fa = peek(1);
                    const Value& fb = peek(0);
                    if (tensorScalarInPlaceFast(fa, fb, TensorEwFast::Rem)) {
                        pop();
                        break;
                    }
                }
                // TODO: support decimal
                if (tryAwaitFutures(peek(0), peek(1)) != FutureStatus::Resolved)
                    goto postInstructionDispatch;

                if (tryDispatchBinaryOperator(opHashMod)) {
                    frame = thread->frames.end() - 1;
                    break;
                }

                try {
                    binaryOp([](Value a, Value b) -> Value { return mod(a,b); });
                } catch (ZeroDivisionError& e) {
                    // See OpCode::Divide — a zero divisor is catchable.
                    if (handleZeroDivision(e.what())) return errorReturn;
                    goto postInstructionDispatch;
                } catch (std::exception& e) {
                    runtimeError(e.what());
                    return errorReturn;
                }
                break;
            }
            case OpCode::And: {
                // Join combine for 'and': [lhs, rhs] on the stack.  Reached
                // either with a signal operand (AndShortCircuit never branches
                // on signals — they must lift into a dataflow node) or with a
                // non-deciding scalar lhs, where the result is simply the rhs.
                if (tryAwaitFutures(peek(0), peek(1)) != FutureStatus::Resolved)
                    goto postInstructionDispatch;
                if (isSignal(peek(0)) || isSignal(peek(1))) {
                    try {
                        binaryOp([](Value a, Value b) -> Value { return land(a,b); });
                    } catch (std::exception& e) {
                        runtimeError(e.what());
                        return errorReturn;
                    }
                } else {
                    Value r = pop();
                    pop();
                    push(r);
                }
                break;
            }
            case OpCode::Or: {
                // Join combine for 'or' — see OpCode::And.
                if (tryAwaitFutures(peek(0), peek(1)) != FutureStatus::Resolved)
                    goto postInstructionDispatch;
                if (isSignal(peek(0)) || isSignal(peek(1))) {
                    try {
                        binaryOp([](Value a, Value b) -> Value { return lor(a,b); });
                    } catch (std::exception& e) {
                        runtimeError(e.what());
                        return errorReturn;
                    }
                } else {
                    Value r = pop();
                    pop();
                    push(r);
                }
                break;
            }
            case OpCode::BitAnd: {
                if (tryAwaitFutures(peek(0), peek(1)) != FutureStatus::Resolved)
                    goto postInstructionDispatch;
                try {
                    binaryOp([](Value a, Value b) -> Value { return band(a,b); });
                } catch (std::exception& e) {
                    runtimeError(e.what());
                    return errorReturn;
                }
                break;
            }
            case OpCode::BitOr: {
                if (tryAwaitFutures(peek(0), peek(1)) != FutureStatus::Resolved)
                    goto postInstructionDispatch;
                try {
                    binaryOp([](Value a, Value b) -> Value { return bor(a,b); });
                } catch (std::exception& e) {
                    runtimeError(e.what());
                    return errorReturn;
                }
                break;
            }
            case OpCode::BitXor: {
                if (tryAwaitFutures(peek(0), peek(1)) != FutureStatus::Resolved)
                    goto postInstructionDispatch;
                try {
                    binaryOp([](Value a, Value b) -> Value { return bxor(a,b); });
                } catch (std::exception& e) {
                    runtimeError(e.what());
                    return errorReturn;
                }
                break;
            }
            case OpCode::BitNot: {
                Value& operand { peek(0) };
                if (tryAwaitFuture(operand) != FutureStatus::Resolved)
                    goto postInstructionDispatch;
                try {
                    push(bnot(pop()));
                } catch (std::exception& e) {
                    runtimeError(e.what());
                    return errorReturn;
                }
                break;
            }
            case OpCode::Pop: ROX_LBL(Pop) {
                pop();
                break;
            }
            case OpCode::StmtAction: {
                // Expression-statement disposition. Peek the top, dispatch by
                // runtime type, and loop (via IP rewind) until the value is
                // popped. Sessions are stacked so nested StmtAction (e.g. an
                // inner expression-statement inside a called action method)
                // doesn't clobber the outer session's iter/lastReceiver state.
                // See plan: i-was-considering-an-whimsical-puzzle.md.

                auto& sessions = thread->stmtActionStack;
                size_t curDepth = thread->frames.size();

                // Drop stale sessions from inner method calls that errored
                // before they could pop their own session.
                while (!sessions.empty() && sessions.back().frameDepth > curDepth)
                    sessions.pop_back();

                // Identify session: same StmtAction site (same IP) at same
                // frame depth means we're continuing; otherwise this is a
                // fresh session.
                if (sessions.empty()
                    || sessions.back().ip != instructionStart
                    || sessions.back().frameDepth != curDepth) {
                    sessions.push_back({instructionStart, curDepth, 0,
                                        Value::nilVal()});
                }
                auto* session = &sessions.back();

                auto endSession = [&]() {
                    if (!sessions.empty())
                        sessions.pop_back();
                    session = nullptr;
                };

                if (++session->iters > Thread::kStmtActionIterCap) {
                    endSession();
                    runtimeError("statement-action chain exceeded depth limit");
                    return errorReturn;
                }

                Value& top = peek(0);

                // Terminal: nil — nothing to do.
                if (top.isNil()) {
                    pop();
                    endSession();
                    break;
                }

                // Object/actor instance with a 'statement action' method?
                ObjObjectType* otype = nullptr;
                if (isObjectInstance(top))
                    otype = asObjectType(asObjectInstance(top)->instanceType);
                else if (isActorInstance(top))
                    otype = asObjectType(asActorInstance(top)->instanceType);

                int32_t saHash = -1;
                if (otype) {
                    // Walk superType chain for an inherited statement-action.
                    for (ObjObjectType* t = otype; t; ) {
                        if (t->statementActionMethodHash >= 0) {
                            saHash = t->statementActionMethodHash;
                            break;
                        }
                        t = t->superType.isNil() ? nullptr : asObjectType(t->superType);
                    }
                }

                if (otype && saHash >= 0) {
                    // Same-instance cycle check: the previous iteration's
                    // receiver returned reference-equal to itself.
                    if (session->lastReceiver.isNonNil()
                        && session->lastReceiver.isObj()
                        && top.isObj()
                        && session->lastReceiver.asObj() == top.asObj()) {
                        endSession();
                        runtimeError("statement-action method returned the same instance — cycle");
                        return errorReturn;
                    }
                    session->lastReceiver = top;

                    // Resolve the statement-action method's closure (walk
                    // supertypes). Statement-action is single-method per type
                    // by validation in defineMethod, so we want any overload
                    // declared at the deepest matching level.
                    Value methodClosure = Value::nilVal();
                    for (ObjObjectType* t = otype; t; ) {
                        if (auto* m = t->firstOverload(saHash)) {
                            methodClosure = m->closure;
                            break;
                        }
                        t = t->superType.isNil() ? nullptr : asObjectType(t->superType);
                    }
                    if (methodClosure.isNil() || !isClosure(methodClosure)) {
                        endSession();
                        runtimeError("statement-action method not found on type");
                        return errorReturn;
                    }

                    // Calling convention for methods: the receiver occupies
                    // peek(argCount) — i.e. the slot that becomes slot 0
                    // (self) of the new frame. With no extra args (CallSpec(0))
                    // the receiver is already at peek(0), so we just invoke
                    // the closure. cf. VM::invokeFromType → call().
                    //
                    // Rewind IP first so that when the called frame returns,
                    // dispatch re-enters this StmtAction opcode and re-inspects
                    // the new top-of-stack (the action method's return value).
                    frame->ip = instructionStart;
                    if (!call(asClosure(methodClosure), CallSpec(0))) {
                        endSession();
                        return errorReturn;
                    }
                    // Switch to the new (called) frame for the dispatch loop.
                    frame = thread->frames.end() - 1;
                    goto postInstructionDispatch;
                }

                // Terminal: ordinary value with no statement action — discard.
                pop();
                endSession();
                break;
            }
            case OpCode::PopN: {
                uint8_t count = readByte();
                for(auto i=0; i<count; i++)
                    pop();
                break;
            }
            case OpCode::PopToCount: {
                // 'jump' stack cleanup: close upvalues for, and pop, every local
                // above the target frame-relative slot count (so the operand stack
                // matches what the jump target expects). Only ever shrinks the stack,
                // so frame->slots stays valid.
                uint16_t keep = readShort();
                Value* target = frame->slots + keep;
                closeUpvalues(target);
                ptrdiff_t slotsIndex = frame->slots - &thread->stack[0];
                ptrdiff_t topIndex = thread->stackTop - thread->stack.begin();
                ptrdiff_t toPop = topIndex - (slotsIndex + keep);
                if (toPop > 0)
                    popN(size_t(toPop));
                break;
            }
            case OpCode::Dup: ROX_LBL(Dup) {
                auto value = peek(0);
                push(value);
                break;
            }
            case OpCode::DupBelow: {
                auto value = peek(1);
                push(value);
                break;
            }
            case OpCode::Swap: {
                std::swap(peek(0), peek(1));
                break;
            }
            case OpCode::MakeConst: {
                Value& top = peek(0);
                top = createFrozenSnapshot(top);
                break;
            }
            case OpCode::CopyInto: {
                // A future on the right (`sig <- actor.f()`) is awaited
                // first, as a native call's argument would be.
                {
                    auto s = tryAwaitFuture(peek(0));
                    if (s == FutureStatus::Pending) goto postInstructionDispatch;
                    if (s == FutureStatus::Error) return errorReturn;
                }
                Value rhs = pop();
                Value lhs = pop();
                if (lhs.isConst()) {
                    runtimeError("Cannot mutate const: copy-into (<-) on const value");
                    return errorReturn;
                }
                try {
                    copyInto(lhs, rhs);
                } catch (std::exception& e) {
                    runtimeError(e.what());
                    return errorReturn;
                }
                push(lhs);
                break;
            }
            case OpCode::SetPropAccessor: {
                // The write-back of `inst.prop <- rhs`.  Stack: [inst, value],
                // where value is what GET_PROP[_CHECK] produced, now mutated
                // in place.  A plain property or dict entry already holds it,
                // so nothing is stored (a const container is not touched);
                // only a property with a setter is handed the result, because
                // its getter's value was a temporary.
                // The retained receiver may still be a future: GET_PROP_CHECK
                // awaited the DUP'd copy, not this slot.
                {
                    auto s = tryAwaitFuture(peek(1));
                    if (s == FutureStatus::Pending) goto postInstructionDispatch;
                    if (s == FutureStatus::Error) return errorReturn;
                }
                ObjString* name = readString();
                Value& inst { peek(1) };
                if (isObjectInstance(inst)) {
                    ObjObjectType* t = asObjectType(asObjectInstance(inst)->instanceType);
                    ustring setterName = ustring("__set_") + name->s;
                    Value setterNameValue = Value::stringVal(setterName);
                    ObjString* setterNameStr = asStringObj(setterNameValue);
                    if (t->methods.find(setterNameStr->hash) != t->methods.end()) {
                        if (inst.isConst()) {
                            runtimeError("Cannot mutate const: assignment to '%s'", toUTF8StdString(name->s).c_str());
                            return errorReturn;
                        }
                        CallSpec callSpec{1};   // __set_<prop>(value), inst as receiver
                        if (!invoke(setterNameStr, callSpec))
                            return errorReturn;
                        frame = thread->frames.end()-1;
                        break;
                    }
                }
                Value value = pop();
                pop();
                push(value);
                break;
            }
            case OpCode::JumpIfFalse: ROX_LBL(JumpIfFalse) {
                uint16_t jumpDist = readShort();
                {
                    auto s = tryAwaitFuture(peek(0));
                    if (s == FutureStatus::Pending) goto postInstructionDispatch;
                    if (s == FutureStatus::Error) return errorReturn;
                }
                // Sampling a signal implicitly here would silently freeze a
                // moment in time (and 'while sig:' would re-lift per
                // iteration) — require an explicit sample instead.
                if (isSignal(peek(0))) {
                    runtimeError("cannot branch on a signal; sample it explicitly "
                                 "(e.g. bool(sig)) or react with 'when ... becomes'");
                    return errorReturn;
                }
                if (isFalsey(peek(0)))
                    frame->ip += jumpDist;
                break;
            }
            case OpCode::JumpIfTrue: ROX_LBL(JumpIfTrue) {
                uint16_t jumpDist = readShort();
                {
                    auto s = tryAwaitFuture(peek(0));
                    if (s == FutureStatus::Pending) goto postInstructionDispatch;
                    if (s == FutureStatus::Error) return errorReturn;
                }
                if (isSignal(peek(0))) {
                    runtimeError("cannot branch on a signal; sample it explicitly "
                                 "(e.g. bool(sig)) or react with 'when ... becomes'");
                    return errorReturn;
                }
                if (isTruthy(peek(0)))
                    frame->ip += jumpDist;
                break;
            }
            case OpCode::AndShortCircuit: {
                uint16_t jumpDist = readShort();
                {
                    auto s = tryAwaitFuture(peek(0));
                    if (s == FutureStatus::Pending) goto postInstructionDispatch;
                    if (s == FutureStatus::Error) return errorReturn;
                }
                // Signals fall through un-popped so the And combine can lift.
                if (!isSignal(peek(0)) && isFalsey(peek(0)))
                    frame->ip += jumpDist;
                break;
            }
            case OpCode::OrShortCircuit: {
                uint16_t jumpDist = readShort();
                {
                    auto s = tryAwaitFuture(peek(0));
                    if (s == FutureStatus::Pending) goto postInstructionDispatch;
                    if (s == FutureStatus::Error) return errorReturn;
                }
                if (!isSignal(peek(0)) && isTruthy(peek(0)))
                    frame->ip += jumpDist;
                break;
            }
            case OpCode::Jump: ROX_LBL(Jump) {
                uint16_t jumpDist = readShort();
                frame->ip += jumpDist;
                break;
            }
            case OpCode::Loop: ROX_LBL(Loop) {
                uint16_t jumpDist = readShort();
                frame->ip -= jumpDist;
                break;
            }
            case OpCode::Call: ROX_LBL(Call) {
                CallSpec callSpec{frame->ip};
                Value& callee { peek(callSpec.argCount) };
                {
                    auto s = tryAwaitValue(callee);
                    if (s == FutureStatus::Pending) goto postInstructionDispatch;
                    if (s == FutureStatus::Error) return errorReturn;
                }

                // Resolve future args for typed parameters (closures only).
                // Native functions use resolveArgMask; this handles Roxal-implemented
                // functions whose typed params should implicitly resolve futures.
                if (isClosure(callee)) {
                    ObjFunction* fn = asFunction(asClosure(callee)->function);
                    if (fn->funcType.has_value()) {
                        auto& ft = fn->funcType.value();
                        if (ft->func.has_value()) {
                            auto& params = ft->func->params;
                            for (size_t i = 0; i < params.size() && i < (size_t)callSpec.argCount; i++) {
                                if (params[i].has_value() && params[i]->type.has_value()) {
                                    Value& arg = peek(callSpec.argCount - 1 - i);
                                    if (isFuture(arg)) {
                                        // Pass through if promised type matches param type
                                        auto pvt = builtinToValueType(params[i]->type.value()->builtin);
                                        if (pvt.has_value() && isFutureAssignableTo(arg, pvt.value()))
                                            continue;
                                        auto s = tryAwaitFuture(arg);
                                        if (s != FutureStatus::Resolved)
                                            goto postInstructionDispatch;
                                    }
                                }
                            }
                        }
                    }
                }

                if (!callValue(callee, callSpec))
                    return errorReturn;

                // Check if a native function needs a future arg resolved
                if (thread->awaitedFuture.isNonNil()) {
                    frame->ip = instructionStart;
                    goto postInstructionDispatch;
                }

                frame = thread->frames.end()-1;

                // Constructor setter cleanup: if callValue() pushed setter frames,
                // they will execute and return, leaving their results on stack.
                // We detect this and clean up after all setters have executed.
                // The cleanup happens later when pendingSetterCount is checked
                // at the start of VM loop iterations.

                break;
            }
            case OpCode::RemoteCall: {
                CallSpec callSpec{frame->ip};
#ifndef ROXAL_COMPUTE_SERVER
                runtimeError("Remote actor calls require ROXAL_COMPUTE_SERVER.");
                return errorReturn;
#else
                Value& hostVal { peek(callSpec.argCount) };
                Value& actorTypeVal { peek(callSpec.argCount + 1) };

                {
                    auto s = tryAwaitValue(hostVal);
                    if (s == FutureStatus::Pending) goto postInstructionDispatch;
                    if (s == FutureStatus::Error) return errorReturn;
                }
                {
                    auto s = tryAwaitValue(actorTypeVal);
                    if (s == FutureStatus::Pending) goto postInstructionDispatch;
                    if (s == FutureStatus::Error) return errorReturn;
                }
                for (int i = 0; i < callSpec.argCount; ++i) {
                    Value& arg = peek(callSpec.argCount - 1 - i);
                    auto s = tryAwaitValue(arg);
                    if (s == FutureStatus::Pending) goto postInstructionDispatch;
                    if (s == FutureStatus::Error) return errorReturn;
                }

                if (!isString(hostVal)) {
                    runtimeError("Remote actor host must be a string.");
                    return errorReturn;
                }
                if (!isObjectType(actorTypeVal) || !asObjectType(actorTypeVal)->isActor) {
                    runtimeError("Remote calls require an actor type.");
                    return errorReturn;
                }

                std::vector<Value> args;
                args.reserve(callSpec.argCount);
                for (int i = 0; i < callSpec.argCount; ++i)
                    args.push_back(peek(callSpec.argCount - 1 - i));

                try {
                    std::string hostPort = toUTF8StdString(asStringObj(hostVal)->s);
                    auto conn = ComputeConnection::connect(hostPort);
                    Value remoteActor = conn->spawnActor(actorTypeVal, args, callSpec);
                    *(thread->stackTop - callSpec.argCount - 2) = remoteActor;
                    popN(callSpec.argCount + 1);
                } catch (const std::exception& e) {
                    runtimeError(e.what());
                    return errorReturn;
                }
                break;
#endif
            }
            case OpCode::Index: ROX_LBL(Index) {
                uint8_t argCount = readByte();
                // fast path: range[int] with non-negative int bounds — the
                // desugared for-in loop's element fetch. Skips the generic
                // dispatch and the double ObjRange::length() computation.
                if (argCount == 1) {
                    const Value& fi = peek(0);
                    const Value& ft = peek(1);
                    if (fi.isInt() && isRange(ft)) {
                        ObjRange* fr = asRange(ft);
                        if ((fr->start.isInt() || fr->start.isNil()) && fr->stop.isInt() &&
                            (fr->step.isInt() || fr->step.isNil())) {
                            const int64_t stepi = fr->step.isNil() ? 1 : fr->step.asIntUnchecked();
                            const int64_t starti = fr->start.isNil() ? 0 : fr->start.asIntUnchecked();
                            const int64_t stopi = fr->stop.asIntUnchecked();
                            if (stepi > 0 && starti >= 0 && stopi >= 0) {
                                int64_t len = 0;
                                if (fr->closed) {
                                    if (starti <= stopi)
                                        len = (stopi - starti) / stepi + 1;
                                } else {
                                    if (starti < stopi)
                                        len = (stopi - starti - 1) / stepi + 1;
                                }
                                const int64_t idx = fi.asIntUnchecked();
                                if (idx >= 0 && idx < len) {
                                    peek(1) = Value::intVal(starti + idx * stepi);
                                    pop();
                                    break;
                                }
                            }
                        }
                    }
                }
                if (tryAwaitFuture(peek(argCount)) != FutureStatus::Resolved)
                    goto postInstructionDispatch;
                if (!indexValue(peek(argCount), argCount))
                    return errorReturn;
                break;
            }
            // TODO: reimplement optimization to use Invoke as single step for object.method()
            //  instead of current two step push & call (see original Antlr visitor compiler impl)
            case OpCode::InvokeOverloadAt: {
                ObjString* method = readString();
                uint16_t overloadIdx = readShort();
                CallSpec callSpec{frame->ip};
                // Resolve future on receiver before method dispatch
                {
                    Value& receiver = peek(callSpec.argCount);
                    if (isFuture(receiver)) {
                        auto s = tryAwaitFuture(receiver);
                        if (s == FutureStatus::Pending) goto postInstructionDispatch;
                        if (s == FutureStatus::Error) return errorReturn;
                    }
                }
                if (!invokeOverloadAt(method, overloadIdx, callSpec))
                    return errorReturn;
                if (thread->awaitedFuture.isNonNil()) {
                    frame->ip = instructionStart;
                    goto postInstructionDispatch;
                }
                frame = thread->frames.end()-1;
                break;
            }
            case OpCode::Invoke: {
                ObjString* method = readString();
                CallSpec callSpec{frame->ip};
                // Resolve future on receiver before method dispatch
                {
                    Value& receiver = peek(callSpec.argCount);
                    if (isFuture(receiver)) {
                        auto s = tryAwaitFuture(receiver);
                        if (s == FutureStatus::Pending) goto postInstructionDispatch;
                        if (s == FutureStatus::Error) return errorReturn;
                    }
                }
                if (!invoke(method, callSpec))
                    return errorReturn;

                // Check if a native function needs a future arg resolved
                if (thread->awaitedFuture.isNonNil()) {
                    frame->ip = instructionStart;
                    goto postInstructionDispatch;
                }

                frame = thread->frames.end()-1;
                break;
            }
            case OpCode::Closure: {
                Value function = readConstant();
                debug_assert_msg(isFunction(function), "Expected a function value for OpCode::Closure");
                Value closure { Value::closureVal(function) };
                ObjFunction* funcObj = asFunction(function);
                if (funcObj->ownerType.isNil() && !asFunction(asClosure(frame->closure)->function)->ownerType.isNil())
                    funcObj->ownerType = asFunction(asClosure(frame->closure)->function)->ownerType;
                push(closure);
                for (int i = 0; i < asClosure(closure)->upvalues.size(); i++) {
                    uint8_t isLocal = readByte();
                    uint8_t index = readByte();
                    Value upvalue; // ObjUpvalue
                    if (isLocal)
                        upvalue = captureUpvalue(*(frame->slots + index));
                    else
                        upvalue = asClosure(frame->closure)->upvalues[index];

                    asClosure(closure)->upvalues[i] = upvalue;
                }
                break;
            }
            case OpCode::CloseUpvalue: {
                closeUpvalues(&(*(thread->stackTop -1)));
                pop();
                break;
            }
            case OpCode::Return: ROX_LBL(Return) {

                try {
                    Value result = opReturn();
                    push(result);

                    // For nested execute() calls, only terminate when we return BELOW the entry depth.
                    // Use < (not <=) because we should only return if we've popped BELOW the entry depth,
                    // which means we've returned from the function that execute() was started for.
                    // Using <= would cause early return when a called function returns, even if the
                    // caller still has code to execute.
                    if (thread->execute_depth > 1 && thread->frames.size() < frame_depth_on_entry) {
                        Value returnVal = pop();

                        return std::make_pair(ExecutionStatus::OK,returnVal);
                    }

                    // For top-level execute(), use original termination logic
                    if (thread->execute_depth == 1 && thread->frames.empty()) {
                        Value returnVal = pop();

                        return std::make_pair(ExecutionStatus::OK,returnVal);
                    }

                    frame = thread->frames.end() -1;
                    if (frame->ip == frame->startIp)
                        thread->frameStart = true;

                } catch (std::runtime_error& e) {
                    runtimeError(std::string(e.what()));
                    return errorReturn;
                }

                break;
            }
            case OpCode::ReturnStore: {
                try {
                    Value result = opReturn();

                    // For nested execute() calls, only terminate when we return BELOW the entry depth
                    // Use < (not <=) to avoid early return when a called function returns
                    if (thread->execute_depth > 1 && thread->frames.size() < frame_depth_on_entry) {
                        return std::make_pair(ExecutionStatus::OK,result);
                    }

                    // For top-level execute(), use original termination logic
                    if (thread->execute_depth == 1 && thread->frames.empty()) {
                        return std::make_pair(ExecutionStatus::OK,result);
                    }

                    // For continuation callbacks, push result to stack like OpCode::Return
                    // so processContinuationDispatch can pop it
                    if (thread->continuationCallbackReturned) {
                        push(result);
                        frame = thread->frames.end() - 1;
                        if (frame->ip == frame->startIp)
                            thread->frameStart = true;
                        break;
                    }

                    CallFrames::iterator parentFrame = frame->parent;
                    #ifdef DEBUG_BUILD
                    assert(parentFrame != thread->frames.end());
                    #endif
                    parentFrame->tailArgValues.push_back(result);

                    frame = thread->frames.end() -1;
                    if (frame->ip == frame->startIp)
                        thread->frameStart = true;

                } catch (std::runtime_error& e) {
                    runtimeError(std::string(e.what()));
                    return errorReturn;
                }

                break;
            }
            case OpCode::ConstNil: ROX_LBL(ConstNil) {
                push(Value::nilVal());
                break;
            }
            case OpCode::GetLocal: ROX_LBL(GetLocal) {
                uint16_t slot = singleByteArg ? readByte() : readShort();
                #ifdef DEBUG_BUILD
                auto stackIndex = (frame->slots - &thread->stack[0]) + slot;
                if (stackIndex >= thread->stack.size())
                    throw std::runtime_error("Stack overflow access");
                #endif
                push(frame->slots[slot]);
                break;
            }
            case OpCode::MoveLocal: ROX_LBL(MoveLocal) {
                uint16_t slot = singleByteArg ? readByte() : readShort();
                #ifdef DEBUG_BUILD
                auto stackIndex = (frame->slots - &thread->stack[0]) + slot;
                if (stackIndex >= thread->stack.size())
                    throw std::runtime_error("Stack overflow access");
                #endif
                push(frame->slots[slot]);
                frame->slots[slot] = Value::nilVal();
                break;
            }
            case OpCode::SetLocal: ROX_LBL(SetLocal) {
                uint16_t slot = singleByteArg ? readByte() : readShort();
                #ifdef DEBUG_BUILD
                auto stackIndex = (frame->slots - &thread->stack[0]) + slot;
                if (stackIndex >= thread->stack.size())
                    throw std::runtime_error("Stack overflow access");
                #endif
                frame->slots[slot] = cloneIfValueSemantics(peek(0));
                break;
            }
            case OpCode::SetIndex: {
                uint8_t argCount = readByte();
                if (tryAwaitFuture(peek(argCount)) != FutureStatus::Resolved)
                    goto postInstructionDispatch;
                // Resolve future on the value being assigned
                if (isFuture(peek(argCount+1))) {
                    auto s = tryAwaitFuture(peek(argCount+1));
                    if (s == FutureStatus::Pending) goto postInstructionDispatch;
                    if (s == FutureStatus::Error) return errorReturn;
                }
                if (peek(argCount).isConst()) {
                    runtimeError("Cannot mutate const: index assignment");
                    return errorReturn;
                }
                try {
                    Value& indexable { peek(argCount) };
                    Value& value { peek(argCount+1) };
                    setIndexValue(indexable, argCount, value);
                } catch (std::exception& e) {
                    runtimeError(e.what());
                    return errorReturn;
                }
                break;
            }
            case OpCode::DefineModuleConst: {
                ObjString* name = readString();
                moduleType()->constVars.insert(name->hash);
                // A declaration replaces a binding an import made: the name is
                // the module's own now.
                const bool imported = !moduleType()->importedVars.empty()
                                      && moduleType()->importedVars.erase(name->hash) > 0;
                // Clone vector/matrix/tensor for by-value semantics
                moduleVars().store(name->hash, name->s, cloneIfValueSemantics(pop()),
                                   /*overwrite=*/imported);
                break;
            }
            case OpCode::DefineModuleVar: {
                ObjString* name = readString();
                // A declaration replaces a binding an import made: the name is
                // the module's own now.
                const bool imported = !moduleType()->importedVars.empty()
                                      && moduleType()->importedVars.erase(name->hash) > 0;
                // Clone vector/matrix/tensor for by-value semantics
                moduleVars().store(name->hash, name->s, cloneIfValueSemantics(pop()),
                                   /*overwrite=*/imported);
                break;
            }
            case OpCode::DefineModuleOverload: {
                // Pop the closure and append it to (or initialize) an OverloadSet
                // bound to `name` in the current module's vars.
                ObjString* name = readString();
                Value newClosure = pop();
                auto& vars { moduleVars() };
                auto existing { vars.load(name->hash) };
                if (!existing.has_value() || existing->isNil()) {
                    auto setObj = newOverloadSetObj(name->s);
                    setObj->add(newClosure);
                    vars.store(name->hash, name->s, Value::objRef(setObj.release()));
                } else if (isOverloadSet(existing.value())) {
                    auto* s = asOverloadSet(existing.value());
                    if (s->importedFromModule) {
                        // Local declarations replace any imported overload set.
                        auto setObj = newOverloadSetObj(name->s);
                        setObj->add(newClosure);
                        vars.store(name->hash, name->s, Value::objRef(setObj.release()));
                    } else {
                        s->add(newClosure);
                    }
                } else if (isClosure(existing.value())) {
                    // Promote: existing single closure + new closure -> OverloadSet.
                    auto setObj = newOverloadSetObj(name->s);
                    setObj->add(existing.value());
                    setObj->add(newClosure);
                    vars.store(name->hash, name->s, Value::objRef(setObj.release()));
                } else {
                    runtimeError("Name '"+name->toStdString()+"' is not a function and cannot be redeclared as an overload");
                    return errorReturn;
                }
                break;
            }
            case OpCode::GetOverloadAt: {
                // Load the OverloadSet by name from module vars and push the
                // closure at the given index. Used for compile-time-resolved
                // overloaded calls — runtime does no dispatch work.
                ObjString* name = readString();
                uint16_t overloadIndex = readShort();
                auto& vars { moduleVars() };
                auto optValue { vars.load(name->hash) };
                if (!optValue.has_value()) {
                    runtimeError("Undefined variable '"+name->toStdString()+"'");
                    return errorReturn;
                }
                Value v = optValue.value();
                if (!isOverloadSet(v)) {
                    runtimeError("Internal: GetOverloadAt expected OverloadSet for '"+name->toStdString()+"'");
                    return errorReturn;
                }
                auto* set = asOverloadSet(v);
                if (overloadIndex >= set->closures.size()) {
                    runtimeError("Internal: GetOverloadAt index out of range");
                    return errorReturn;
                }
                push(set->closures[overloadIndex]);
                break;
            }
            case OpCode::DefineLocalOverload: {
                // For the FIRST decl of an overloaded local name, the closure
                // was just pushed and the slot IS the top of stack — wrap it
                // in a fresh OverloadSet in place (no pop). For SUBSEQUENT
                // decls, the slot already holds the OverloadSet at a lower
                // position and the new closure is at top — pop and append.
                uint16_t slot = singleByteArg ? readByte() : readShort();
                Value& topRef = peek(0);
                Value& slotRef = frame->slots[slot];
                if (&topRef == &slotRef) {
                    // First decl: wrap the closure at slot/top in place.
                    auto setObj = newOverloadSetObj(ustring());
                    setObj->add(slotRef);
                    slotRef = Value::objRef(setObj.release());
                } else {
                    // Subsequent decl: pop the closure off top, append to the
                    // OverloadSet at slot.
                    Value newClosure = pop();
                    if (!isOverloadSet(slotRef)) {
                        runtimeError("Internal: DefineLocalOverload expected OverloadSet at slot");
                        return errorReturn;
                    }
                    asOverloadSet(slotRef)->add(newClosure);
                }
                break;
            }
            case OpCode::GetLocalOverloadAt: {
                uint16_t slot = singleByteArg ? readByte() : readShort();
                uint16_t overloadIndex = readShort();
                Value v = frame->slots[slot];
                if (!isOverloadSet(v)) {
                    runtimeError("Internal: GetLocalOverloadAt expected OverloadSet in slot");
                    return errorReturn;
                }
                auto* set = asOverloadSet(v);
                if (overloadIndex >= set->closures.size()) {
                    runtimeError("Internal: GetLocalOverloadAt index out of range");
                    return errorReturn;
                }
                push(set->closures[overloadIndex]);
                break;
            }
            case OpCode::GetModuleVar: ROX_LBL(GetModuleVar) {
                ObjString* name = readString();
                auto& vars { moduleVars() };
                auto optValue { vars.load(name->hash) };
                if (optValue.has_value()) {
                    Value value = optValue.value();
                    if (inDataflowBody_ && value.isObj())
                        value = value.constRef();
                    push(value);
                }
                else {
                    runtimeError("Undefined variable '"+name->toStdString()+"'");
                    return errorReturn;
                }
                break;
            }
            case OpCode::MoveModuleVar: {
                ObjString* name = readString();
                if (inDataflowBody_) {
                    runtimeError("Cannot modify module variable '" + name->toStdString() + "' from dataflow function");
                    return errorReturn;
                }
                auto& vars { moduleVars() };
                auto optValue { vars.load(name->hash) };
                if (!optValue.has_value()) {
                    runtimeError("Undefined variable '"+name->toStdString()+"'");
                    return errorReturn;
                }
                push(optValue.value());
                vars.storeIfExists(name->hash, name->s, Value::nilVal());
                break;
            }
            case OpCode::GetModuleVarSignal: {
                ObjString* name = readString();
                auto& vars { moduleVars() };
                auto optValue { vars.load(name->hash) };
                if (!optValue.has_value()) {
                    runtimeError("Undefined variable '"+name->toStdString()+"'");
                    return errorReturn;
                }

                Value value = optValue.value();

                // If the value is a future that resolves to a signal, resolve it first
                if (isFuture(value)) {
                    auto s = tryAwaitFuture(value);
                    if (s == FutureStatus::Pending) goto postInstructionDispatch;
                    if (s == FutureStatus::Error) return errorReturn;
                    // Update the module variable with the resolved value
                    if (isSignal(value)) {
                        vars.store(name->hash, name->s, value);
                    }
                }

                if (isSignal(value)) {
                    push(value);
                    break;
                }

                Value signal = vars.ensureSignal(name->hash, name->s, name->toStdString());
                if (signal.isNil()) {
                    runtimeError("Cannot monitor variable '" + name->toStdString() + "'");
                    return errorReturn;
                }
                push(signal);
                break;
            }
            case OpCode::SetModuleVar: ROX_LBL(SetModuleVar) {
                ObjString* name = readString();
                if (inDataflowBody_) {
                    runtimeError("Cannot modify module variable '" + name->toStdString() + "' from dataflow function");
                    return errorReturn;
                }
                if (moduleType()->constVars.find(name->hash) != moduleType()->constVars.end()) {
                    runtimeError("Cannot assign to module constant '" + toUTF8StdString(name->s) + "'");
                    return errorReturn;
                }
                auto& vars { moduleVars() };
                // set new value, but leave it on stack (as assignment is an expression)
                // Clone vector/matrix/tensor for by-value semantics
                bool stored = vars.storeIfExists(name->hash, name->s, cloneIfValueSemantics(peek(0)));
                if (!stored) { // not stored, since not existing
                    runtimeError("Undefined variable '"+name->toStdString()+"'");
                    return errorReturn;
                }
                break;
            }
            case OpCode::SetNewModuleVar: {
                ObjString* name = readString();
                if (inDataflowBody_) {
                    runtimeError("Cannot modify module variable '" + name->toStdString() + "' from dataflow function");
                    return errorReturn;
                }
                auto& vars { moduleVars() };

                // only automatic declaration of globals on assignment when
                //   at module level scope
                bool moduleScope = true; // FIXME: set false if not in module scope

                bool exists = vars.exists(name->hash);
                if (!exists && !moduleScope) {
                    runtimeError("Undefined variable '"+name->toStdString()+"'");
                    return errorReturn;
                }

                if (moduleType()->constVars.find(name->hash) != moduleType()->constVars.end()) {
                    runtimeError("Cannot assign to module constant '" + toUTF8StdString(name->s) + "'");
                    return errorReturn;
                }

                // Clone vector/matrix/tensor for by-value semantics
                vars.store(name->hash, name->s, cloneIfValueSemantics(peek(0)), /*overwrite=*/true);

                break;
            }
            case OpCode::GetUpvalue: {
                uint16_t slot = singleByteArg ? readByte() : readShort();
                push(*asUpvalue(asClosure(frame->closure)->upvalues[slot])->location);
                break;
            }
            case OpCode::SetUpvalue: {
                uint16_t slot = singleByteArg ? readByte() : readShort();
                // Clone vector/matrix/tensor for by-value semantics
                *(asUpvalue(asClosure(frame->closure)->upvalues[slot])->location) = cloneIfValueSemantics(peek(0));
                break;
            }
            case OpCode::NewRange: {
                bool closed = ((readByte() & 1) > 0);
                if (!peek(2).isNil() && !peek(2).isNumber()) {
                    runtimeError("The start bound of a range must be a number");
                    return errorReturn;
                }
                if (!peek(1).isNil() && !peek(1).isNumber()) {
                    runtimeError("The stop bound of a range must be a number");
                    return errorReturn;
                }
                if (!peek(0).isNil() && !peek(0).isNumber()) {
                    runtimeError("The step of a range must be a number");
                    return errorReturn;
                }
                auto rangeVal = Value::rangeVal(peek(2),peek(1),peek(0),closed);
                popN(3);
                push(rangeVal);
                break;
            }
            case OpCode::NewList: {
                int eltCount = readByte();
                std::vector<Value> elts {};
                elts.reserve(eltCount);
                // top of stack is last list elt by index
                for(int i=0; i<eltCount;i++)
                    elts.push_back(peek(eltCount-i-1));
                for(int i=0; i<eltCount;i++) pop();
                push(Value::listVal(elts));
                break;
            }
            case OpCode::NewDict: {
                int entryCount = readByte();
                std::vector<std::pair<Value,Value>> entries {};
                entries.reserve(entryCount);
                // top of stack is last dict entry (the value)
                for(int i=0; i<entryCount;i++) {
                    entries.push_back(std::make_pair(peek(2*(entryCount-1-i)+1),
                                                     peek(2*(entryCount-1-i))));
                }
                for(int i=0; i<entryCount*2;i++) pop();
                push(Value::dictVal(entries));
                break;
            }
            case OpCode::NewVector: {
                int eltCount = readByte();
                Eigen::VectorXd vals(eltCount);

                // Check if any element is a quantity; if so, extract SI values
                bool hasQuantity = false;
                bool hasBareNonZero = false;
                for (int i = 0; i < eltCount; i++) {
                    Value elt = peek(eltCount - i - 1);
                    if (isObjectInstance(elt))
                        hasQuantity = true;
                    else if (elt.isNumber()) {
                        double v = elt.isReal() ? elt.asReal() : static_cast<double>(elt.asInt());
                        if (v != 0.0) hasBareNonZero = true;
                    }
                }

                if (hasQuantity) {
                    if (hasBareNonZero)
                        throw std::runtime_error("vector literal mixes non-zero bare numbers with quantity values");
                    std::array<int32_t,4> dims = {0,0,0,0};
                    bool isDimensioned = false;
                    for (int i = 0; i < eltCount; i++) {
                        double siVal;
                        if (!tryExtractQuantity(peek(eltCount - i - 1), siVal, dims, isDimensioned, /*requireMatchingDims=*/false))
                            throw std::runtime_error("vector literal with quantities: all elements must be quantities or zero");
                        vals[i] = siVal;
                    }
                } else {
                    for (int i = 0; i < eltCount; i++)
                        vals[i] = toType(ValueType::Real, peek(eltCount - i - 1), false).asReal();
                }

                for (int i = 0; i < eltCount; i++) pop();
                push(Value::vectorVal(vals));
                break;
            }
            case OpCode::NewMatrix: {
                int rowCount = readByte();
                if (rowCount == 0) {
                    push(Value::matrixVal());
                    break;
                }
                if (!isVector(peek(rowCount-1))) {
                    runtimeError("matrix literal rows must be vectors");
                    return errorReturn;
                }
                int colCount = asVector(peek(rowCount-1))->length();
                Eigen::MatrixXd mat(rowCount, colCount);
                for(int r=0; r<rowCount; ++r) {
                    Value rowVal = peek(rowCount - r - 1);
                    if (!isVector(rowVal)) {
                        runtimeError("matrix literal rows must be vectors");
                        return errorReturn;
                    }
                    ObjVector* vec = asVector(rowVal);
                    if (vec->length() != colCount) {
                        runtimeError("matrix rows must have equal length");
                        return errorReturn;
                    }
                    for(int c=0; c<colCount; ++c)
                        mat(r,c) = vec->vec()[c];
                }
                for(int i=0; i<rowCount; ++i) pop();
                push(Value::matrixVal(mat));
                break;
            }
            case OpCode::IfDictToKeys: {
                Value& maybeDict = peek(0);
                if (!isDict(maybeDict)) {
                    auto s = tryAwaitValue(maybeDict);
                    if (s == FutureStatus::Pending) goto postInstructionDispatch;
                    if (s == FutureStatus::Error) return errorReturn;
                }
                if (isDict(maybeDict)) {
                    Value d { maybeDict };
                    pop();
                    auto keys { asDict(d)->keys() };
                    push(Value::listVal(keys));
                }
                break;
            }
            case OpCode::IfDictToItems: {
                Value& maybeDict = peek(0);
                if (!isDict(maybeDict)) {
                    auto s = tryAwaitValue(maybeDict);
                    if (s == FutureStatus::Pending) goto postInstructionDispatch;
                    if (s == FutureStatus::Error) return errorReturn;
                }
                if (isDict(maybeDict)) {
                    Value d { maybeDict };
                    pop();
                    auto vecItemPairs { asDict(d)->items() };
                    Value listItems { Value::listVal() };
                    for(const auto& item : vecItemPairs) {
                        Value itemList { Value::listVal() };
                        asList(itemList)->append(item.first);
                        asList(itemList)->append(item.second);
                        asList(listItems)->append(itemList);
                    }
                    push(listItems);
                }
                break;
            }
            case OpCode::ToType:
            case OpCode::ToTypeStrict: {
                bool strict = (instruction == OpCode::ToTypeStrict);
                uint8_t typeByte = readByte();
                ValueType targetVT = ValueType(typeByte);
                Value val = pop();

                // Future pass-through: if promised type matches target, no resolution needed
                if (isFuture(val) && isFutureAssignableTo(val, targetVT)) {
                    push(val);
                    break;
                }
                // Future with mismatched/unknown type: resolve before converting
                if (isFuture(val)) {
                    auto s = val.tryResolveFuture();
                    if (s == FutureStatus::Pending) {
                        push(val);
                        frame->ip = instructionStart;
                        thread->awaitedFuture = val;
                        goto postInstructionDispatch;
                    }
                    if (s == FutureStatus::Error) return errorReturn;
                    // val is now resolved — fall through to conversion
                }

                Value typeSpec = Value::typeSpecVal(targetVT);
                auto outcome = tryConvertValue(val, typeSpec, strict, /*implicitCall=*/true,
                                               Thread::PendingConversion::Kind::TypeConversion);
                switch (outcome.result) {
                    case ConversionResult::AlreadyCorrectType:
                        push(val);
                        break;
                    case ConversionResult::ConvertedSync:
                        push(outcome.convertedValue);
                        break;
                    case ConversionResult::NeedsAsyncFrame:
                        frame = thread->frames.end() - 1;
                        break;
                    case ConversionResult::Failed:
                        runtimeError("unable to convert " + val.typeName()
                                     + " to " + to_string(targetVT));
                        return errorReturn;
                }
                break;
            }
            case OpCode::ToTypeSpec:
            case OpCode::ToTypeSpecStrict: {
                bool strict = (instruction == OpCode::ToTypeSpecStrict);
                Value typeSpec = pop();
                Value val = pop();

                // Future pass-through: if promised type matches target, no resolution needed
                if (isFuture(val) && isFutureAssignableTo(val, typeSpec)) {
                    push(val);
                    break;
                }
                // Future with mismatched/unknown type: resolve before converting
                if (isFuture(val)) {
                    auto s = val.tryResolveFuture();
                    if (s == FutureStatus::Pending) {
                        // Re-push val then typeSpec (instruction pops typeSpec first, then val)
                        push(val);
                        push(typeSpec);
                        frame->ip = instructionStart;
                        thread->awaitedFuture = val;
                        goto postInstructionDispatch;
                    }
                    if (s == FutureStatus::Error) return errorReturn;
                    // val is now resolved — fall through to conversion
                }

                auto outcome = tryConvertValue(val, typeSpec, strict, /*implicitCall=*/true,
                                               Thread::PendingConversion::Kind::TypeConversion);
                switch (outcome.result) {
                    case ConversionResult::AlreadyCorrectType:
                        push(val);
                        break;
                    case ConversionResult::ConvertedSync:
                        push(outcome.convertedValue);
                        break;
                    case ConversionResult::NeedsAsyncFrame:
                        // tryConvertValue set up the call frame; result will land on stack
                        frame = thread->frames.end() - 1;
                        break;
                    case ConversionResult::Failed:
                        runtimeError("unable to convert " + val.typeName()
                                     + " to " + typeSpec.typeName());
                        return errorReturn;
                }
                break;
            }
            case OpCode::CheckReturnList:
            case OpCode::CheckDeclList: {
                // Arity guard for the two places a list is unpacked positionally
                // into a known number of slots: a declared '-> [T0,..,TN-1]'
                // return, and a 'var [a, b] = ...' declaration.  Peek-only — the
                // list stays on the stack for the per-element sequence that
                // follows.
                const bool isReturn = (instruction == OpCode::CheckReturnList);
                if (isFuture(peek(0))) {
                    auto s = tryAwaitFuture(peek(0));
                    if (s == FutureStatus::Pending) goto postInstructionDispatch;
                    if (s == FutureStatus::Error) return errorReturn;
                }
                uint8_t expected = readByte();
                const Value& v = peek(0);
                const std::string subject = isReturn
                    ? ("function declares " + std::to_string(expected) + " return values")
                    : ("declaration has " + std::to_string(expected) + " targets");
                if (!isList(v)) {
                    runtimeError(subject + " but the "
                                 + (isReturn ? "returned value" : "value") + " is a " + v.typeName());
                    return errorReturn;
                }
                if (asList(v)->length() != int32_t(expected)) {
                    runtimeError(subject + " but the "
                                 + (isReturn ? "returned list" : "list")
                                 + " has " + std::to_string(asList(v)->length()) + " elements");
                    return errorReturn;
                }
                break;
            }
            case OpCode::EventOn: {
                uint8_t modeByte = readByte();
                // mode encoding: bits 0-1 = base mode, bit 2 = target filter present
                uint8_t baseMode = modeByte & 0x03;
                bool hasTargetFilter = (modeByte & 0x04) != 0;
                bool requireChangesKeyword = (baseMode == 1) || (baseMode == 3);
                bool disallowSignalTargets = (baseMode == 2);
                bool matchOnBecomes = (baseMode == 3);

                Value closureVal = pop();
                Value targetFilterVal = hasTargetFilter ? pop() : Value::nilVal();
                Value matchVal = matchOnBecomes ? pop() : Value::nilVal();
                Value eventVal = pop();
                if (!isClosure(closureVal)) {
                    runtimeError("EVENT_ON expects event/signal and closure");
                    return errorReturn;
                }
                // A handler belongs to the thread that registers it.  A node
                // body runs on whichever thread evaluates the node, once per
                // evaluation: each run would add another handler, to a thread
                // the script does not own.
                if (inDataflowBody_) {
                    runtimeError("cannot register a 'when' handler from inside a dataflow node body");
                    return errorReturn;
                }

                ObjEventType* ev = nullptr;
                if (isSignal(eventVal)) {
                    if (disallowSignalTargets) {
                        runtimeError("signal handlers must use 'changes'");
                        return errorReturn;
                    }
                    ObjSignal* sigObj = asSignal(eventVal);
                    ev = sigObj->ensureChangeEventType();
                    Value signalVal = eventVal; // save signal ref before overwriting
                    eventVal = sigObj->changeEventType;
                    thread->eventToSignal[eventVal.weakRef()] = signalVal.weakRef();
                } else if (isEventType(eventVal)) {
                    if (matchOnBecomes) {
                        runtimeError("'becomes' is only valid with signals");
                        return errorReturn;
                    }
                    if (requireChangesKeyword) {
                        runtimeError("'changes' is only valid with signals");
                        return errorReturn;
                    }
                    ev = asEventType(eventVal);
                } else {
                    runtimeError("EVENT_ON expects event/signal and closure");
                    return errorReturn;
                }

                // record this handler on the current thread
                Value key = eventVal.weakRef();
                thread->eventHandlers[key].push_back(Thread::HandlerRegistration{
                    closureVal,
                    matchOnBecomes ? std::make_optional(matchVal) : std::nullopt,
                    hasTargetFilter ? std::make_optional(targetFilterVal) : std::nullopt
                });

                // track the handler thread and subscribe the closure to the event
                auto* closure = asClosure(closureVal);
                closure->handlerThread = thread;
                ev->subscribers.push_back(closureVal.weakRef());
                break;
            }
            case OpCode::EventOff: {
                Value closureVal = pop();
                Value eventVal = pop();
                if (!isClosure(closureVal) || !(isEventType(eventVal) || isSignal(eventVal))) {
                    runtimeError("EVENT_OFF expects event/signal and closure");
                    return errorReturn;
                }

                ObjEventType* ev = nullptr;
                if (isEventType(eventVal)) {
                    ev = asEventType(eventVal);
                } else {
                    ObjSignal* sigObj = asSignal(eventVal);
                    ev = sigObj->ensureChangeEventType();
                    eventVal = sigObj->changeEventType;
                    thread->eventToSignal.erase(eventVal.weakRef());
                }

                Value key = eventVal.weakRef();
                auto it = thread->eventHandlers.find(key);
                if (it != thread->eventHandlers.end()) {
                    auto& handlers = it->second;
                    for(auto hit = handlers.begin(); hit != handlers.end(); ) {
                        if (hit->closure.isAlive() && asClosure(hit->closure) == asClosure(closureVal))
                            hit = handlers.erase(hit);
                        else
                            ++hit;
                    }
                    if (handlers.empty())
                        thread->eventHandlers.erase(it);
                }

                {
                    ObjClosure* target = asClosure(closureVal);
                    ev->subscribers.erase_if([target](const Value& sub) {
                        return sub.isAlive() && asClosure(sub) == target;
                    });
                }

                break;
            }
            case OpCode::SetupExcept: {
                uint16_t off = readShort();
                CallFrame::ExceptionHandler h;
                h.handlerIp = frame->ip + off;
                h.stackDepth = thread->stackTop - thread->stack.begin();
                h.frameDepth = thread->frames.size();
                frame->exceptionHandlers.push_back(h);
                break;
            }
            case OpCode::EndExcept: {
                if (!frame->exceptionHandlers.empty())
                    frame->exceptionHandlers.pop_back();
                break;
            }
            case OpCode::AssertFail: {
                // A failed assert.  Build the failure text -- the asserted
                // expression as written, plus each side's value when the
                // condition was a comparison -- and raise it as an
                // AssertionError, which is catchable like any other exception
                // and carries the pieces in .detail for programmatic use.
                uint8_t flags = readByte();
                // The constant index is ALWAYS two bytes here (see
                // emitOpArgsBytesPlusIndex), so read it directly rather than
                // through readConstant(), whose width follows the opcode's
                // double-byte bit.
                uint16_t exprConstIdx = readShort();
                const auto& assertConstants =
                    asFunction(asClosure(frame->closure)->function)->chunk->constants;
                #ifdef DEBUG_BUILD
                if (exprConstIdx >= assertConstants.size())
                    throw std::runtime_error("AssertFail constant index out of range");
                #endif
                Value exprText = assertConstants[exprConstIdx];
                bool hasMessage = (flags & 0x1) != 0;
                bool hasOperands = (flags & 0x2) != 0;

                Value right, left, userMessage;
                if (hasOperands) {
                    right = pop();
                    left = pop();
                }
                if (hasMessage)
                    userMessage = pop();

                std::string text = "assertion failed";
                if (isString(exprText) && !asStringObj(exprText)->s.isEmpty())
                    text += ": " + toUTF8StdString(asStringObj(exprText)->s);
                if (hasOperands) {
                    text += "\n  left:  " + assertOperandRepr(left);
                    text += "\n  right: " + assertOperandRepr(right);
                }
                if (hasMessage) {
                    Value asText = toType(ValueType::String, userMessage, false);
                    text += "\n  " + toUTF8StdString(asStringObj(asText)->s);
                }

                Value detail = Value::dictVal();
                asDict(detail)->store(Value::stringVal(toUnicodeString("expression")), exprText);
                if (hasOperands) {
                    asDict(detail)->store(Value::stringVal(toUnicodeString("left")), left);
                    asDict(detail)->store(Value::stringVal(toUnicodeString("right")), right);
                }
                if (hasMessage)
                    asDict(detail)->store(Value::stringVal(toUnicodeString("message")), userMessage);

                Value excType = globals.load(toUnicodeString("AssertionError")).value();
                raiseException(Value::exceptionVal(
                    Value::stringVal(toUnicodeString(text)), excType, Value::nilVal(), detail));
                // raiseException rewrote the frame stack, so the cached frame
                // pointer must be refreshed before dispatching again -- unless
                // the raise went uncaught or was stashed for actor forwarding,
                // in which case there is no frame to continue on (mirrors both
                // OpCode::Throw and handleZeroDivision).
                if (hasRuntimeError() || thread->frames.empty() || thread->deferredFatal.active)
                    return errorReturn;
                frame = thread->frames.end()-1;
                break;
            }
            case OpCode::Throw: {
                // Resolve future before throwing
                if (isFuture(peek(0))) {
                    auto s = tryAwaitFuture(peek(0));
                    if (s == FutureStatus::Pending) goto postInstructionDispatch;
                    if (s == FutureStatus::Error) return errorReturn;
                }
                Value exc = pop();
                if (!unwindToExceptionHandler(exc))
                    return errorReturn;
                frame = thread->frames.end()-1;   // cached-frame refresh
                break;
            }
            case OpCode::ObjectType: {
                ObjString* name = readString();
                // Forward-decl support: if a placeholder of the same kind was
                // hoisted to the module slot at module-load top, reuse that
                // identity so any earlier captured reference (e.g. another
                // type's property type annotation) sees the populated type.
                {
                    auto opt = moduleVars().load(name->hash);
                    if (opt.has_value() && isObjectType(opt.value())) {
                        auto t = asObjectType(opt.value());
                        if (!t->isActor && !t->isInterface && !t->isEnumeration) {
                            push(opt.value());
                            break;
                        }
                    }
                }
                Value tv { Value::objectTypeVal(name->s, false) }; // ObjObjectType
                if (!thread->frames.empty()) {
                    auto frame = thread->frames.end()-1;
                    ObjModuleType* mod = asModuleType(asFunction(asClosure(frame->closure)->function)->moduleType);
                    auto it = mod->cstructArch.find(name->hash);
                    if (it != mod->cstructArch.end()) {
                        auto t { asObjectType(tv) };
                        t->isCStruct = true;
                        t->cstructArch = it->second;
                    }
                }
                push(tv);
                break;
            }
            case OpCode::ActorType: {
                ObjString* name = readString();
                {
                    auto opt = moduleVars().load(name->hash);
                    if (opt.has_value() && isObjectType(opt.value())) {
                        auto t = asObjectType(opt.value());
                        if (t->isActor) {
                            push(opt.value());
                            break;
                        }
                    }
                }
                Value tv { Value::objectTypeVal(name->s, true) }; // ObjObjectType
                if (!thread->frames.empty()) {
                    auto frame = thread->frames.end()-1;
                    ObjModuleType* mod = asModuleType(asFunction(asClosure(frame->closure)->function)->moduleType);
                    auto it = mod->cstructArch.find(name->hash);
                    if (it != mod->cstructArch.end()) {
                        auto t { asObjectType(tv) };
                        t->isCStruct = true;
                        t->cstructArch = it->second;
                    }
                }
                push(tv);
                break;
            }
            case OpCode::InterfaceType: {
                // interface types are represented as object types (but are abstract - all abstract methods)
                ObjString* name = readString();
                {
                    auto opt = moduleVars().load(name->hash);
                    if (opt.has_value() && isObjectType(opt.value())) {
                        auto t = asObjectType(opt.value());
                        if (t->isInterface) {
                            push(opt.value());
                            break;
                        }
                    }
                }
                Value tv { Value::objectTypeVal(name->s, false, true) };
                if (!thread->frames.empty()) {
                    auto frame = thread->frames.end()-1;
                    ObjModuleType* mod = asModuleType(asFunction(asClosure(frame->closure)->function)->moduleType);
                    auto it = mod->cstructArch.find(name->hash);
                    if (it != mod->cstructArch.end()) {
                        auto t { asObjectType(tv) };
                        t->isCStruct = true;
                        t->cstructArch = it->second;
                    }
                }
                push(tv);
                break;
            }
            case OpCode::EnumerationType: {
                ObjString* name = readString();
                {
                    auto opt = moduleVars().load(name->hash);
                    if (opt.has_value() && isObjectType(opt.value())) {
                        auto t = asObjectType(opt.value());
                        if (t->isEnumeration) {
                            push(opt.value());
                            break;
                        }
                    }
                }
                Value tv { Value::objectTypeVal(name->s, false, false, true) };
                if (!thread->frames.empty()) {
                    auto frame = thread->frames.end()-1;
                    ObjModuleType* mod = asModuleType(asFunction(asClosure(frame->closure)->function)->moduleType);
                    auto it = mod->cstructArch.find(name->hash);
                    if (it != mod->cstructArch.end()) {
                        auto t { asObjectType(tv) };
                        t->isCStruct = true;
                        t->cstructArch = it->second;
                    }
                }
                push(tv);
                break;
            }
            case OpCode::EventType: {
                ObjString* name = readString();
                {
                    auto opt = moduleVars().load(name->hash);
                    if (opt.has_value() && isEventType(opt.value())) {
                        push(opt.value());
                        break;
                    }
                }
                Value tv { Value::objVal(newEventTypeObj(name->s)) };
                push(tv);
                break;
            }
            case OpCode::Property: {
                try {
                    defineProperty(readString());
                } catch (std::exception& e) {
                    runtimeError(e.what());
                    return errorReturn;
                }
                break;
            }
            case OpCode::EventPayload: {
                try {
                    defineEventPayload(readString());
                } catch (std::exception& e) {
                    runtimeError(e.what());
                    return errorReturn;
                }
                break;
            }
            case OpCode::EventExtend: {
                try {
                    extendEventType();
                } catch (std::exception& e) {
                    runtimeError(e.what());
                    return errorReturn;
                }
                pop();
                break;
            }
            case OpCode::Method: {
                try {
                    defineMethod(readString());
                } catch (std::exception& e) {
                    runtimeError(e.what());
                    return errorReturn;
                }
                break;
            }
            case OpCode::EnumLabel: {
                try {
                    defineEnumLabel(readString());
                } catch (std::exception& e) {
                    runtimeError(e.what());
                    return errorReturn;
                }
                break;
            }
            case OpCode::NestedType: {
                ObjString* name = readString();
                Value accessVal = peek(0);
                Value nestedTypeVal = peek(1);
                ObjObjectType* enclosingType = asObjectType(peek(2));
                ast::Access access = (accessVal.isBool() && accessVal.asBool())
                    ? ast::Access::Private : ast::Access::Public;
                enclosingType->nestedTypes[name->hash] = {name->s, nestedTypeVal, access};
                popN(2);
                break;
            }
            case OpCode::Extend: {
                if (!isObjectType(peek(1))) {
                    runtimeError("Super type to extend must be an object or actor type");
                    return errorReturn;
                }
                ObjObjectType* superType = asObjectType(peek(1));
                ObjObjectType* subType = asObjectType(peek(0));

                // object cannot extend an actor
                if (superType->isActor && !subType->isActor) {
                    runtimeError("A type object cannot extend an actor, only another object type");
                    return errorReturn;
                }

                // an interface can only extend another interface; a non-interface
                // can only extend a non-interface.
                if (subType->isInterface && !superType->isInterface) {
                    runtimeError("Interface '" + toUTF8StdString(subType->name) +
                                 "' can only extend another interface, not '" +
                                 toUTF8StdString(superType->name) + "'");
                    return errorReturn;
                }
                if (!subType->isInterface && superType->isInterface) {
                    runtimeError("Type '" + toUTF8StdString(subType->name) +
                                 "' cannot extend interface '" +
                                 toUTF8StdString(superType->name) + "' (use 'implements' instead)");
                    return errorReturn;
                }

                // Record the inheritance relationship and copy properties.
                // Idempotent: the compiler re-runs this opcode once a
                // forward-referenced super type's body has completed (see
                // visit(File) forward re-linkage), so a re-run must converge on
                // the state a single run in declaration order produces.
                subType->superType = Value::objRef(superType);
                for (const auto& kv : superType->properties) {
                    auto existing = subType->properties.find(kv.first);
                    if (existing == subType->properties.end()) {
                        subType->properties.insert(kv);
                        continue;
                    }
                    // Already present: either the inherited copy from an earlier
                    // run (same declaring owner -- keep), or a name the sub declared
                    // itself before the super's body arrived -- the same error
                    // defineProperty raises when the super is complete first.
                    bool sameOwner = existing->second.ownerType.isNil() || kv.second.ownerType.isNil()
                                  || asObjectType(existing->second.ownerType) == asObjectType(kv.second.ownerType);
                    if (!sameOwner) {
                        runtimeError("Duplicate property '" + toUTF8StdString(kv.second.name) +
                                     "' declared in type " + (subType->isActor ? "actor " : "object ") +
                                     toUTF8StdString(subType->name));
                        return errorReturn;
                    }
                }
                {
                    // parent-first, then the sub's own (non-inherited) names
                    std::vector<int32_t> order(superType->propertyOrder.begin(), superType->propertyOrder.end());
                    std::unordered_set<int32_t> seen(order.begin(), order.end());
                    for (int32_t h : subType->propertyOrder)
                        if (seen.insert(h).second)
                            order.push_back(h);
                    subType->propertyOrder = std::move(order);
                }
                subType->nestedTypes.insert(superType->nestedTypes.cbegin(), superType->nestedTypes.cend());
                pop();
                break;
            }
            case OpCode::Implements: {
                // Stack from emitter (top to bottom): implementer, iface, ...
                if (!isObjectType(peek(0))) {
                    runtimeError("Implementer must be an object or actor type");
                    return errorReturn;
                }
                if (!isObjectType(peek(1))) {
                    runtimeError("Implements target must be an interface type");
                    return errorReturn;
                }
                ObjObjectType* implementer = asObjectType(peek(0));
                ObjObjectType* iface       = asObjectType(peek(1));
                if (!iface->isInterface) {
                    runtimeError("Cannot implement non-interface type '" +
                                 toUTF8StdString(iface->name) + "'");
                    return errorReturn;
                }
                if (implementer->isInterface) {
                    runtimeError("Interfaces cannot implement (only extend)");
                    return errorReturn;
                }

                // Idempotent (re-run by the forward re-linkage once a forward-
                // referenced interface has completed): list each interface once.
                bool alreadyListed = std::any_of(implementer->implementedInterfaces.begin(),
                                                 implementer->implementedInterfaces.end(),
                                                 [&](const Value& v) { return asObjectType(v) == iface; });
                if (!alreadyListed)
                    implementer->implementedInterfaces.push_back(Value::objRef(iface));

                std::string err = checkInterfaceConformance(implementer, iface);
                if (!err.empty()) {
                    runtimeError(err);
                    return errorReturn;
                }

                // Java-style inheritance of concrete interface members:
                // copy the interface's concrete properties (only consts at this
                // point — sugar abstract accessors are stored as methods, not
                // properties, so they don't appear here) and nested types
                // into the implementer. `insert` semantics: implementer's own
                // declarations win on name conflict; among multiple interfaces,
                // the first listed wins. Mirrors Extend's parent->child copy
                // (VM.cpp Extend handler).
                for (const auto& kv : iface->properties) {
                    if (implementer->properties.find(kv.first) == implementer->properties.end()) {
                        implementer->properties.insert(kv);
                        implementer->propertyOrder.push_back(kv.first);
                    }
                }
                for (const auto& kv : iface->nestedTypes) {
                    implementer->nestedTypes.insert(kv);
                }

                // Pop both: the duplicate implementer pushed by the emitter,
                // AND the iface. The original implementer (pushed earlier for
                // the type body) remains for the trailing OpCode::Pop.
                popN(2);
                break;
            }
            case OpCode::ImportModule: {
                // The runtime half of an import statement (see OpCode).  The
                // compile-time half (loading the module, binding the name)
                // already happened; this runs the body, once per VM, or a
                // builtin's _init.
                Value moduleVal = readConstant();
                debug_assert_msg(isModuleType(moduleVal), "ImportModule expects a module constant");
                ObjModuleType* module = asModuleType(moduleVal);

                Value callee { Value::nilVal() };
                if (module->kind == ModuleKind::Builtin) {
                    auto initFn = module->vars.load(toUnicodeString("_init"));
                    if (initFn.has_value() && isClosure(*initFn))
                        callee = *initFn;
                } else {
                    auto expected = ObjModuleType::InitState::NotStarted;
                    if (module->initState.compare_exchange_strong(expected,
                                                                  ObjModuleType::InitState::Running)) {
                        module->initOwner.store(thread->id(), std::memory_order_relaxed);
                        if (!isFunction(module->initFunction)) {
                            runtimeError("module '" + toUTF8StdString(module->fullName)
                                         + "' has no compiled body (its compilation failed)");
                            return errorReturn;
                        }
                        callee = Value::closureVal(module->initFunction);
                    } else if (expected == ObjModuleType::InitState::Running
                               && module->initOwner.load(std::memory_order_relaxed) != thread->id()) {
                        runtimeError("module '" + toUTF8StdString(module->fullName)
                                     + "' is being initialized by another thread");
                        return errorReturn;
                    }
                    // Done, or Running on this thread (a circular import): the
                    // module is used as it is, partly initialized, as in Python.
                }

                if (callee.isNil()) {
                    push(Value::nilVal());
                    break;
                }

                // Call with no arguments: the callee slot becomes the frame's
                // slot 0 and receives the result on return, exactly as
                // Closure + Call did.
                push(callee);
                CallSpec callSpec(uint16_t(0));
                if (!callValue(callee, callSpec))
                    return errorReturn;
                frame = thread->frames.end()-1;
                if (module->kind != ModuleKind::Builtin)
                    frame->initsModule = true;
                break;
            }
            case OpCode::ImportModuleVars: {
                // given a list of var identifiers and two module types, copy the list of vars from
                //  one module's vars to the other (copy the declarations, not deep copying values)

                Value symbolsList { peek(2) };
                Value fromModule { peek(1) };
                Value toModule { peek(0) };

                //std::cout << "importing module vars " << objListToString(asList(symbolsList)) << " from " << fromModule << " to " << toModule << std::endl;

                #ifdef DEBUG_BUILD
                assert(isList(symbolsList));
                assert(isModuleType(fromModule));
                assert(isModuleType(toModule));
                #endif

                auto symbolsListObj { asList(symbolsList) };

                if (symbolsListObj->length() > 0) {

                    auto fromModuleType { asModuleType(fromModule) };
                    auto toModuleType { asModuleType(toModule) };

                    // OverloadSets need special handling: clone them on import
                    // and tag the clone as importedFromModule. This lets a
                    // subsequent local FuncDecl (DefineModuleOverload) replace
                    // them rather than appending to imported overloads — local
                    // declarations take precedence.
                    // REPL-mode: when re-importing into the REPL's own
                    // module (e.g. after `reload` + re-run), overwrite stale
                    // bindings so the freshly-loaded module's values become
                    // visible. For all other targets, keep prior semantics
                    // (overwrite=false — first import wins).
                    const bool replReimport = (replModuleType() == toModuleType);

                    auto storeImported = [&](int32_t hash, const ustring& name, const Value& v) {
                        if (replReimport || !toModuleType->vars.exists(hash))
                            toModuleType->importedVars.insert(hash);
                        if (v.isObj() && isOverloadSet(v)) {
                            auto cloneObj = newOverloadSetObj(name);
                            auto* src = asOverloadSet(v);
                            cloneObj->closures = src->closures;
                            cloneObj->importedFromModule = true;
                            toModuleType->vars.store(hash, name,
                                                     Value::objRef(cloneObj.release()),
                                                     /*overwrite=*/replReimport);
                        } else {
                            toModuleType->vars.store(hash, name, v,
                                                     /*overwrite=*/replReimport);
                        }
                    };

                    // special case, if list is just [*], then import all symbols
                    const auto& firstElement { symbolsListObj->getElement(0) };
                    if (isString(firstElement) && asStringObj(firstElement)->s == "*") {
                        fromModuleType->vars.forEach(
                            [&](const VariablesMap::NameValue& nameValue) {
                                storeImported(nameValue.first.hashCode(), nameValue.first, nameValue.second);
                            });
                    }
                    else { // import the symbols explicitly listed
                        for(const auto& symbol : symbolsListObj->getElements()) {
                            const auto& symbolString { asStringObj(symbol) };
                            auto optValue { fromModuleType->vars.load(symbolString->hash) };
                            const auto& name { symbolString->s };

                            if (!optValue.has_value()) {
                                runtimeError("Symbol '"+toUTF8StdString(name)+"' not found in imported module "+toUTF8StdString(fromModuleType->name));
                                return errorReturn;
                            }
                            storeImported(symbolString->hash, name, optValue.value());
                        }
                    }
                }

                popN(3);
                break;
            }
            case OpCode::Nop: ROX_LBL(Nop) {
                break;
            }
            default:
                #ifdef DEBUG_BUILD
                runtimeError("Invalid instruction "+std::to_string(int(instruction)));
                #endif
                return std::make_pair(ExecutionStatus::RuntimeError,Value::nilVal());
                break;
        }

#if ROXAL_THREADED_DISPATCH
        // Fast re-dispatch trampoline: every handler `break` lands
        // here.  When nothing inter-instruction is pending (the guarded
        // conditions above are the COMPLETE set the epilogue + loop top act
        // on), fetch/decode the next opcode and jump straight to its handler,
        // skipping the epilogue and preamble entirely.  The decode below is
        // an exact copy of the loop-top decode; `thread->frameStart = false`
        // is deliberately omitted (the guard guarantees it is already false).
        if (!interInstrWorkPending()) [[likely]] {
            instructionStart = frame->ip;
            singleByteArg = true;
            instructionByte = readByte();
            if ((instructionByte & DoubleByteArg) == 0)
                instruction = OpCode(instructionByte);
            else {
                instruction = OpCode(instructionByte & ~DoubleByteArg);
                singleByteArg = false;
            }
            #ifdef DEBUG_BUILD
            if (opcodeProfilingEnabled.load(std::memory_order_relaxed)) {
                size_t opcodeIndex = static_cast<size_t>(instruction);
                if (opcodeIndex < opcodeProfileCounts.size())
                    opcodeProfileCounts[opcodeIndex].fetch_add(1, std::memory_order_relaxed);
            }
            #endif
            goto *dispatchTable.e[uint8_t(instruction)];
        }
#endif // ROXAL_THREADED_DISPATCH

        // Deadline check - after every instruction
        if (hasDeadline && TimePoint::currentTime() >= deadline) {
            return yieldReturn;
        }

        // Host UI event-loop busy-pump: while actively executing, service the host
        // loop (e.g. Qt) at a throttled cadence so its UI stays responsive. pump()
        // is cheap when nothing is pending; the throttle only avoids a per-
        // instruction syscall storm. Main thread only; no-op in the default build.
        // (Placed before postInstructionDispatch so it runs on the execution path,
        //  not while parked — the threadSleep block below pumps the idle case.)
        if (hostEventLoop_ && onMainThread()) {
            auto nowUs = TimePoint::currentTime().microSecs();
            if (nowUs - lastHostPumpUs_ >= kHostPumpIntervalUs) {
                hostEventLoop_->pump();
                lastHostPumpUs_ = nowUs;
            }
        }

        postInstructionDispatch:

        if (valueGC.isCollectionRequested()) {
            // RT yield-out (see the entry-poll comment above): never park a
            // yield-section / rtYieldOnGC thread -- yield to the host like a
            // deadline expiry.  The frame state stays resumable and rooted.
            if (rtYieldForGC()) {
                return yieldReturn;
            }
            if (mayPark())
                valueGC.safepoint(*thread);
        }

        // are we supposed to be sleeping?  If so, block until the sleep time is over
        //  or until we get a wakeup signal (for a possible event)
        // if we've slept for long enough, reset the flag and continue execution
        if (thread->threadSleep) {
            auto now = TimePoint::currentTime();
            if (now >= thread->threadSleepUntil) {
                thread->threadSleep = false;
            }
            else {
                // If deadline-limited, yield instead of blocking -- once a due
                // event has had its chance to start (a handler or an `until`
                // interrupt clears threadSleep).  Continue only when one did:
                // this path skips the per-instruction deadline check, so
                // looping on an event that is not yet due would overrun the
                // slice.
                if (hasDeadline) {
                    if (!dispatchEventsBeforeBlockedYield())
                        return errorReturn;
                    if (thread->threadSleep)
                        return yieldReturn;
                }
                else {
                    auto sleepTarget = thread->threadSleepUntil.load();

                    auto waitTime = sleepTarget - now;
                    if (waitTime.microSecs() > 0) {
                        // When a host UI loop is installed (main thread), block on it so
                        // host events wake us immediately; else the plain sleep condvar.
                        hostOrCondVarWait(thread.get(), waitTime);
                    }
                    // Note: threadSleep stays true if we haven't reached original sleep target
                }
            }
        }

        // Sleep while awaiting a future (separate from threadSleep to avoid
        // interfering with wait() builtin semantics).  The 1ms is a polling
        // fallback; resolving the future wakes the thread (Thread::wake()).
        if (thread->awaitedFuture.isNonNil()) {
            ObjFuture* fut = asFuture(thread->awaitedFuture);
            if (fut->future.wait_for(std::chrono::microseconds(0)) == std::future_status::ready) {
                thread->awaitedFuture = Value::nilVal();
            } else {
                // If deadline-limited, yield instead of blocking -- after the
                // dispatch the woken blocking path would do (an anyof() relay
                // resolves the awaited future that way).  A handler that
                // started is not awaiting anything -- the await was set aside
                // with the rest of this activation's wait state -- and runs
                // now, as one started during a sleep does.
                if (hasDeadline) {
                    if (!dispatchEventsBeforeBlockedYield())
                        return errorReturn;
                    if (thread->awaitedFuture.isNonNil())
                        return yieldReturn;
                } else {
                    // Woken by whatever resolves the future; the 1ms is the
                    // fallback (and a host UI loop's pump interval).
                    waitForFuture(thread, fut, TimeDuration::milliSecs(1));
                }
            }
        }

        if (thread->pendingWaitFor.isNonNil()) {
            Value& waitTarget = thread->pendingWaitFor;
            /*if (isList(waitTarget)) {
                ObjList* list = asList(waitTarget);
                bool allResolved = true;
                for (auto& element : list->getElements()) {
                    auto s = tryResolveValue(element);
                    if (s == FutureStatus::Error)
                        return errorReturn;
                    if (s == FutureStatus::Pending) {
                        thread->awaitedFuture = element;
                        allResolved = false;
                        break;
                    }
                }
                if (allResolved)
                    thread->pendingWaitFor = Value::nilVal();
            } else*/
            if (isFuture(waitTarget)) {
                auto s = tryResolveValue(waitTarget);
                if (s == FutureStatus::Error) {
                    // tryResolveValue called raiseException, which has either
                    // set up an exception handler in a Roxal frame (and we
                    // should let execute() continue at that handler) or
                    // escalated to runtimeError (which sets the global flag,
                    // caught at the top of the next loop iteration).
                    thread->waitSuspension.clear();
                    thread->pendingWaitFor = Value::nilVal();
                    thread->awaitedFuture = Value::nilVal();
                    if (hasRuntimeError())
                        return errorReturn;
                    // Refresh frame pointer; raiseException may have unwound.
                    if (!thread->frames.empty())
                        frame = thread->frames.end()-1;
                    goto postInstructionDispatch;
                }
                if (s == FutureStatus::Pending) {
                    thread->awaitedFuture = waitTarget;
                } else {
                    if (thread->waitSuspension.active() &&
                        thread->waitSuspension.resultMode ==
                            Thread::WaitSuspension::ResultMode::PendingWaitTarget) {
                        thread->waitSuspension.storedValue = waitTarget;
                    }
                    thread->pendingWaitFor = Value::nilVal();
                }
            } else {
                thread->pendingWaitFor = Value::nilVal();
            }
        }

        // pendingWaitFor may have promoted a future into awaitedFuture above,
        // so gate on it again before executing another opcode.
        if (thread->awaitedFuture.isNonNil()) {
            ObjFuture* fut = asFuture(thread->awaitedFuture);
            if (fut->future.wait_for(std::chrono::microseconds(0)) == std::future_status::ready) {
                thread->awaitedFuture = Value::nilVal();
            } else {
                if (hasDeadline) {
                    if (!dispatchEventsBeforeBlockedYield())   // see above
                        return errorReturn;
                    if (thread->awaitedFuture.isNonNil())
                        return yieldReturn;
                } else {
                    // Woken by whatever resolves the future; the 1ms is the
                    // fallback (and a host UI loop's pump interval).
                    waitForFuture(thread, fut, TimeDuration::milliSecs(1));
                }
            }
        }

        // Fast guards: the dispatch functions are no-ops unless one of these
        // flags is set (each checks exactly these before doing any work), and
        // this tail runs after EVERY instruction — skip the call overhead on
        // the overwhelmingly common nothing-pending case. Identical conditions
        // checked at identical frequency, so event latency is unchanged.
        // (dispatch.active alone is deliberately not a trigger: with no handler
        // return and no pending events, the call is a pure no-op then too.)
        //
        // Continuation first: a callback's Return leaves its result on top of
        // the stack for processContinuationDispatch, and an event dispatch
        // that STARTS a handler pushes the handler's closure and argument over
        // it -- the continuation would then take the event argument as the
        // callback's result (and its cleanup would remove the handler's
        // slots).  The two "returned" flags are never set together (each
        // comes from one Return, consumed here before the next instruction),
        // so the order matters only for a fresh event arriving as a callback
        // returns.
        if (thread->continuationCallbackReturned) {
            if (!processContinuationDispatch())
                return errorReturn;
        }

        if (isExitRequested() ||
            thread->eventHandlerJustReturned ||
            thread->pendingEventCount.load(std::memory_order_acquire) != 0) {
            if (!processEventDispatch())
                return errorReturn;
        }

        if (thread->waitSuspension.active())   // the lambda's own first gate, hoisted
            finalizeWaitSuspension();

        // Refresh frame pointer after processing events/continuations, as
        // frames may have been pushed onto or popped from the frame stack
        if (!thread->frames.empty())
            frame = thread->frames.end()-1;

    } // for

    } catch (const std::exception& e) {
        runtimeError("%s", e.what());
        return errorReturn;
    }

    return std::make_pair(ExecutionStatus::OK, Value::nilVal());

}


std::atomic<std::uint64_t> g_roxalEventTurns{0};

bool VM::processPendingEvents()
{
    g_roxalEventTurns.fetch_add(1, std::memory_order_relaxed);
#ifdef __EMSCRIPTEN__
    // Wasm: this frame holds event Values across handler invocation (which
    // re-enters the interpreter and can park); see callNativeFn note.
    SimpleMarkSweepGC::GCNoParkScope nativeCover;
#endif

    if (isExitRequested()) return false;

    if (thread->pendingEventCount.load(std::memory_order_acquire) == 0)
        return true;

    Thread::PendingEvent tev;

    // Drop events that are no longer alive or have no handlers
    while(thread->pendingEvents.pop_if([&](const Thread::PendingEvent& e){
                return !e.eventType.isAlive() ||
                        thread->eventHandlers.count(e.eventType) == 0;
            }, tev)) {
        size_t previous = thread->pendingEventCount.fetch_sub(1, std::memory_order_acq_rel);
        assert(previous > 0);
        thread->eventHandlers.erase(tev.eventType);
    }

    if (thread->pendingEventCount.load(std::memory_order_acquire) == 0)
        return true;

    auto now = TimePoint::currentTime();
    if (thread->pendingEvents.pop_if([&](const Thread::PendingEvent& e){
            return e.when <= now && e.eventType.isAlive() &&
                    thread->eventHandlers.count(e.eventType) > 0;
        }, tev)) {
        size_t previous = thread->pendingEventCount.fetch_sub(1, std::memory_order_acq_rel);
        assert(previous > 0);
        auto handlersIt = thread->eventHandlers.find(tev.eventType);
        // Collect oneShot relay handlers that fire so they can be removed
        // after the loop (we can't mutate the vector during iteration).
        std::vector<Obj*> firedRelayClosures;
        if (handlersIt != thread->eventHandlers.end()) {
            for(const auto& handler : handlersIt->second) {
                // Check target filter before invoking handler
                if (handler.targetFilter.has_value() && isEventInstance(tev.instance)) {
                    auto* inst = asEventInstance(tev.instance);
                    static const int32_t targetHash = toUnicodeString("target").hashCode();
                    auto it = inst->payload.find(targetHash);
                    if (it == inst->payload.end()) {
                        continue;  // No target property, skip this handler
                    }
                    const Value& eventTarget = it->second;
                    if (!eventTarget.equals(handler.targetFilter.value(), /*strict=*/false)) {
                        continue;  // Target doesn't match filter, skip this handler
                    }
                }

                // Check matchValue filter for 'becomes' handlers
                if (handler.matchValue.has_value() && isEventInstance(tev.instance)) {
                    auto* inst = asEventInstance(tev.instance);
                    static const int32_t valueHash = toUnicodeString("value").hashCode();
                    auto it = inst->payload.find(valueHash);
                    if (it == inst->payload.end()) {
                        continue;
                    }
                    const Value& sample = it->second;
                    if (!sample.equals(handler.matchValue.value(), /*strict=*/false)) {
                        continue;
                    }
                }

                // (No wait state to juggle here: a user handler runs through
                // invokeClosure, which sets the thread's wait state aside for
                // the nested execution and restores it afterwards.)
                if (handler.closure == conditionalInterruptClosure) {
                    bool raise = true;
                    auto sigIt = thread->eventToSignal.find(tev.eventType);
                    if (sigIt != thread->eventToSignal.end()) {
                        Value sigVal = sigIt->second;
                        if (!sigVal.isAlive()) {
                            thread->eventToSignal.erase(sigIt);
                            raise = false;
                        } else {
                            Value sigStrong = sigVal.strongRef();
                            if (!sigStrong.isNil() && isSignal(sigStrong)) {
                                ObjSignal* sigObj = asSignal(sigStrong);
                                Value cur = sigObj->signal->lastValue();
                                if (cur.isBool() && cur.asBool()) {
                                    raise = true;
                                } else {
                                    raise = false;
                                }
                            } else {
                                raise = false;
                            }
                        }
                    }
                    if (raise) {
                        // The interrupted wait is over: its handler runs now
                        thread->threadSleep = false;
                        Value excType = globals.load(toUnicodeString("ConditionalInterrupt")).value();
                        Value exc = Value::exceptionVal(Value::nilVal(), excType);
                        raiseException(exc);
                    }
                } else if (isClosure(handler.closure)
                           && combinatorRelayFunction.isNonNil()
                           && asClosure(handler.closure)->function.asObj() == combinatorRelayFunction.asObj()) {
                    // Sentinel relay: route directly to the combinator's
                    // notifySlotReady (no user closure invoked). Idempotent
                    // — already-fulfilled combinators silently ignore.
                    Value cbStrong = handler.combinatorTarget.strongRef();
                    if (!cbStrong.isNil() && isCombinator(cbStrong)) {
                        asCombinator(cbStrong)->notifySlotReady(
                            handler.combinatorSlot, tev.instance);
                    }
                    if (handler.oneShot)
                        firedRelayClosures.push_back(handler.closure.asObj());
                } else {
                    auto closureObj = asClosure(handler.closure);
                    // Skip handler if closure has been cleaned up (function is nil)
                    if (closureObj->function.isNil()) {
                        continue;
                    }

                    std::vector<Value> handlerArgs;
                    int arity = asFunction(closureObj->function)->arity;
                    if (arity > 0) {
                        // Check if event instance is nil or no longer valid
                        if (tev.instance.isNil()) {
                            continue;
                        }
                        // Ensure we have a strong reference to the event instance
                        Value strongInstance = tev.instance.strongRef();
                        if (strongInstance.isNil() || !isEventInstance(strongInstance)) {
                            continue;
                        }
                        handlerArgs.push_back(strongInstance);
                    }
                    // A handler is not part of a node body it interrupts
                    // (see invokeNextEventHandler).
                    const bool interruptedBody = inDataflowBody_;
                    inDataflowBody_ = false;
                    auto result = invokeClosure(closureObj, handlerArgs);
                    inDataflowBody_ = interruptedBody;

                    if (result.first != ExecutionStatus::OK)
                        return false;
                }
            }
            // Remove oneShot combinator-relay handlers that fired this cycle
            // (active fire-time cleanup so subscriptions don't accumulate).
            if (!firedRelayClosures.empty()) {
                std::unordered_set<Obj*> firedSet(firedRelayClosures.begin(), firedRelayClosures.end());
                auto& vec = handlersIt->second;
                vec.erase(std::remove_if(vec.begin(), vec.end(),
                    [&](const Thread::HandlerRegistration& r) {
                        return r.closure.isNonNil() && firedSet.count(r.closure.asObj()) > 0;
                    }), vec.end());
                if (vec.empty()) {
                    thread->eventHandlers.erase(handlersIt);
                }
                // Prune matching weak entries from the event's subscriber list.
                Value evStrong = tev.eventType.strongRef();
                if (!evStrong.isNil() && isEventType(evStrong)) {
                    asEventType(evStrong)->subscribers.erase_if(
                        [&](const Value& sub) {
                            return sub.isNonNil() && firedSet.count(sub.asObj()) > 0;
                        });
                }
            }
        }
    }
    return true;
}


bool VM::invokeNextEventHandler()
{
    auto& dispatch = thread->eventDispatch;
    auto& tev = dispatch.currentEvent;

    while (dispatch.nextHandlerIndex < dispatch.handlerSnapshot.size()) {
        const auto& handler = dispatch.handlerSnapshot[dispatch.nextHandlerIndex];
        dispatch.nextHandlerIndex++;

        // Check target filter before invoking handler
        if (handler.targetFilter.has_value() && isEventInstance(tev.instance)) {
            auto* inst = asEventInstance(tev.instance);
            static const int32_t targetHash = toUnicodeString("target").hashCode();
            auto it = inst->payload.find(targetHash);
            if (it == inst->payload.end()) {
                continue;  // No target property, skip this handler
            }
            const Value& eventTarget = it->second;
            if (!eventTarget.equals(handler.targetFilter.value(), /*strict=*/false)) {
                continue;  // Target doesn't match filter, skip this handler
            }
        }

        // Check matchValue filter for 'becomes' handlers
        if (handler.matchValue.has_value() && isEventInstance(tev.instance)) {
            auto* inst = asEventInstance(tev.instance);
            static const int32_t valueHash = toUnicodeString("value").hashCode();
            auto it = inst->payload.find(valueHash);
            if (it == inst->payload.end()) {
                continue;
            }
            const Value& sample = it->second;
            if (!sample.equals(handler.matchValue.value(), /*strict=*/false)) {
                continue;
            }
        }

        // ConditionalInterrupt: handle inline (no frame push needed)
        if (handler.closure == conditionalInterruptClosure) {
            bool raise = true;
            auto sigIt = thread->eventToSignal.find(tev.eventType);
            if (sigIt != thread->eventToSignal.end()) {
                Value sigVal = sigIt->second;
                if (!sigVal.isAlive()) {
                    thread->eventToSignal.erase(sigIt);
                    raise = false;
                } else {
                    Value sigStrong = sigVal.strongRef();
                    if (!sigStrong.isNil() && isSignal(sigStrong)) {
                        ObjSignal* sigObj = asSignal(sigStrong);
                        Value cur = sigObj->signal->lastValue();
                        if (cur.isBool() && cur.asBool()) {
                            raise = true;
                        } else {
                            raise = false;
                        }
                    } else {
                        raise = false;
                    }
                }
            }
            if (raise) {
                // Finish the dispatch before raising the exception so that
                // unwindFrame does not need to clear it redundantly.
                dispatch.active = false;
                // Clear threadSleep so the exception handler runs immediately
                // (matches original processPendingEvents behaviour where
                // threadSleep was set to false before every handler).
                thread->threadSleep = false;
                Value excType = globals.load(toUnicodeString("ConditionalInterrupt")).value();
                Value exc = Value::exceptionVal(Value::nilVal(), excType);
                raiseException(exc);
                // raiseException modified the frame/IP state directly;
                // return true so execute() continues with the exception handler.
                return true;
            }
            continue;
        }

        // Combinator relay: handle inline (no frame push, no user code run)
        if (isClosure(handler.closure)
            && combinatorRelayFunction.isNonNil()
            && asClosure(handler.closure)->function.asObj() == combinatorRelayFunction.asObj()) {
            Value cbStrong = handler.combinatorTarget.strongRef();
            if (!cbStrong.isNil() && isCombinator(cbStrong)) {
                asCombinator(cbStrong)->notifySlotReady(
                    handler.combinatorSlot, tev.instance);
            }
            // Active fire-time cleanup: remove the matching oneShot
            // HandlerRegistration from the live map and the matching weak
            // ref from the event's subscribers. Safe — runs on the
            // registering thread. The handlerSnapshot we're iterating is a
            // copy, so this mutation doesn't affect dispatch.
            if (handler.oneShot) {
                Obj* relayObj = handler.closure.asObj();
                auto regIt = thread->eventHandlers.find(tev.eventType);
                if (regIt != thread->eventHandlers.end()) {
                    auto& vec = regIt->second;
                    vec.erase(std::remove_if(vec.begin(), vec.end(),
                        [&](const Thread::HandlerRegistration& r) {
                            return r.closure.isNonNil() && r.closure.asObj() == relayObj;
                        }), vec.end());
                    if (vec.empty()) thread->eventHandlers.erase(regIt);
                }
                Value evStrong = tev.eventType.strongRef();
                if (!evStrong.isNil() && isEventType(evStrong)) {
                    asEventType(evStrong)->subscribers.erase_if(
                        [&](const Value& sub) {
                            return sub.isNonNil() && sub.asObj() == relayObj;
                        });
                }
            }
            continue;
        }

        auto closureObj = asClosure(handler.closure);

        // Skip handler if closure has been cleaned up (function is nil)
        if (closureObj->function.isNil()) {
            continue;
        }

        // Push closure + args (same stack layout as invokeClosure / OpCode::Call)
        int arity = asFunction(closureObj->function)->arity;
        push(Value::objRef(closureObj));
        if (arity > 0) {
            if (tev.instance.isNil()) {
                pop(); // pop closure
                continue;
            }
            Value strongInstance = tev.instance.strongRef();
            if (strongInstance.isNil() || !isEventInstance(strongInstance)) {
                pop(); // pop closure
                continue;
            }
            push(strongInstance);
        }

        // The handler is a separate activation from the one it interrupts:
        // set the interrupted one's wait state aside until the handler
        // returns (processEventDispatch, Phase 1) or is unwound
        // (unwindFrame).  Done only once a frame is certain to be pushed -- a
        // handler skipped above must leave the state alone, or a sleeping
        // wait() would be cut short by an event nothing handled.
        dispatch.waitMark = thread->setAsideWaitState(thread->frames.size());
        // ...and it is not part of a node body it interrupts: the body's
        // restrictions (frozen module variables, no signal writes, no network
        // changes) are not the handler's.
        dispatch.interruptedDataflowBody = inDataflowBody_;
        inDataflowBody_ = false;

        CallSpec spec(arity > 0 ? 1 : 0);
        if (!call(closureObj, spec)) {
            thread->restoreWaitState(dispatch.waitMark);
            inDataflowBody_ = dispatch.interruptedDataflowBody;
            return false;
        }

        // Mark the new frame as an event handler so opReturn can flag it
        thread->frames.back().isEventHandler = true;
        return true;  // frame pushed; main loop will execute it
    }

    return false;  // no more applicable handlers
}


bool VM::processEventDispatch()
{
    if (isExitRequested()) return false;

    auto& dispatch = thread->eventDispatch;

    // Phase 1: If an event handler just returned, clean up and try the next handler
    if (thread->eventHandlerJustReturned) {
        thread->eventHandlerJustReturned = false;

        // Discard the handler's return value (event handlers are procs → nil)
        pop();

        assert(!thread->threadSleep);

        // The interrupted activation carries on waiting where it left off
        thread->restoreWaitState(dispatch.waitMark);
        inDataflowBody_ = dispatch.interruptedDataflowBody;

        // Try to invoke the next handler for the current event
        if (invokeNextEventHandler())
            return true;  // next handler frame pushed

        // All handlers for this event have been processed
        dispatch.active = false;
    }

    // Phase 2: Check for new pending events.
    //
    // Do NOT start a new event dispatch while one is still in flight (a
    // handler frame is executing, or more handlers remain for the current
    // event).  The dispatch state is a single slot per thread —
    // handlerSnapshot / nextHandlerIndex / waitMark — and
    // this loop runs once per dispatched instruction, so without this
    // gate a second pending event starts a NESTED dispatch from inside
    // the first event's handler frame and clobbers all of it.  The
    // observable corruption: the nested save overwrites a saved SLEEPING
    // state with "awake", so after the restores a thread suspended in
    // wait() resumes immediately (waits collapse to ~the first event's
    // arrival time); the clobbered snapshot/index can also strand the
    // outer dispatch entirely (waits hang).  Events stay queued; when
    // the in-flight handler returns, Phase 1 above advances/completes
    // the current dispatch and falls through here to start the next
    // one in the same call.  One event dispatch at a time per thread.
    if (dispatch.active)
        return true;

    if (thread->pendingEventCount.load(std::memory_order_acquire) == 0)
        return true;

    Thread::PendingEvent tev;

    // Drop events that are no longer alive or have no handlers
    while(thread->pendingEvents.pop_if([&](const Thread::PendingEvent& e){
                return !e.eventType.isAlive() ||
                        thread->eventHandlers.count(e.eventType) == 0;
            }, tev)) {
        size_t previous = thread->pendingEventCount.fetch_sub(1, std::memory_order_acq_rel);
        assert(previous > 0);
        thread->eventHandlers.erase(tev.eventType);
    }

    if (thread->pendingEventCount.load(std::memory_order_acquire) == 0)
        return true;

    auto now = TimePoint::currentTime();
    if (thread->pendingEvents.pop_if([&](const Thread::PendingEvent& e){
            return e.when <= now && e.eventType.isAlive() &&
                    thread->eventHandlers.count(e.eventType) > 0;
        }, tev)) {
        size_t previous = thread->pendingEventCount.fetch_sub(1, std::memory_order_acq_rel);
        assert(previous > 0);
        auto handlersIt = thread->eventHandlers.find(tev.eventType);
        if (handlersIt != thread->eventHandlers.end()) {
            // Start a new event dispatch: snapshot the handler list and invoke
            // the first applicable handler.
            dispatch.active = true;
            dispatch.currentEvent = tev;
            dispatch.handlerSnapshot = handlersIt->second;
            dispatch.nextHandlerIndex = 0;

            if (invokeNextEventHandler())
                return true;  // first handler frame pushed

            // No applicable handlers after filtering
            dispatch.active = false;
        }
    }

    return true;
}


bool VM::pushContinuationCall(ObjClosure* closure, const std::vector<Value>& args)
{
    return pushContinuationCall(closure, args, std::vector<ustring>{}, Value::nilVal());
}

bool VM::pushContinuationCall(ObjClosure* closure, const std::vector<Value>& args,
                              const std::vector<ustring>& argNames,
                              const Value& receiver)
{
    // A method reads `this` from its frame's slot 0, which is the callee slot,
    // so a receiver goes there in place of the closure.
    push(receiver.isNil() ? Value::objRef(closure) : receiver);
    for (const auto& arg : args)
        push(arg);

    CallSpec spec(args.size());
    bool anyNamed = false;
    for (const auto& n : argNames)
        if (!n.isEmpty()) { anyNamed = true; break; }
    if (anyNamed) {
        spec.allPositional = false;
        spec.args.clear();
        for (size_t i = 0; i < args.size(); ++i) {
            CallSpec::ArgSpec aspec {};
            const ustring& name = i < argNames.size() ? argNames[i] : ustring();
            if (name.isEmpty())
                aspec.positional = true;
            else {
                aspec.positional = false;
                aspec.paramNameHash = 0x8000 | (name.hashCode() & 0x7fff);
            }
            spec.args.push_back(aspec);
        }
    }

    const size_t entryFrames = thread->frames.size();
    if (!call(closure, spec))
        return false;

    // Flag the CALLEE frame: when a parameter's default has to be evaluated,
    // call() stacks those frames on top of the callee, and it is the callee's
    // return that completes the continuation.
    thread->frames[entryFrames].isContinuationCallback = true;
    if (thread->hasContinuation())
        thread->currentContinuation().callbackFrameDepth = entryFrames + 1;
    return true;
}

void VM::clearContinuation()
{
    thread->popContinuation();
}

bool VM::processContinuationDispatch()
{
    if (!thread->continuationCallbackReturned)
        return true;

    thread->continuationCallbackReturned = false;

    if (!thread->hasContinuation()) {
        // Check for closure param conversion (uses isContinuationCallback but not nativeContinuation)
        if (thread->hasClosureParamConversion()) {
            Value result = pop();
            return processClosureParamConversion(result);
        }
        return true;  // No active continuation
    }

    // Check if a closure param conversion is active AND its callback frame just returned
    // (i.e., the returning frame is deeper than the native continuation's callback frame).
    // This happens when a Roxal function with typed params is called inside a native
    // param conversion body.
    if (thread->hasClosureParamConversion()) {
        auto& closureConv = thread->currentClosureParamConversion();
        auto& cont = thread->currentContinuation();
        // If the current frame depth is past the native continuation's callback depth,
        // this return belongs to the closure param conversion, not the native continuation.
        if (thread->frames.size() >= closureConv.targetFrameDepth
            && cont.callbackFrameDepth > 0
            && thread->frames.size() < cont.callbackFrameDepth) {
            Value result = pop();
            return processClosureParamConversion(result);
        }
    }

    auto& cont = thread->currentContinuation();

    // Get closure return value from stack
    Value result = pop();

    // Invoke handler - it may push another frame or finalize
    size_t contDepth = thread->nativeContinuationStack.size();
    bool ok = cont.onComplete(*this, result);

    // If handler pushed another callback frame for this continuation (next iteration),
    // continue. Use callbackFrameDepth to distinguish "this continuation's next iteration"
    // from "an outer continuation's callback frame that happens to be on top."
    if (!thread->frames.empty() && thread->frames.back().isContinuationCallback
        && thread->frames.size() == cont.callbackFrameDepth)
        return ok;

    // This continuation is done — clean up
    // Re-acquire reference since stack may have changed during onComplete
    auto& doneCont = thread->currentContinuation();
    if (doneCont.resultSlotIndex >= 0) {
        Value finalResult = pop();
        auto stackBase = thread->stack.begin() + doneCont.stackBaseIndex;
        if (thread->stackTop >= stackBase) {
            size_t itemsToPop = static_cast<size_t>(thread->stackTop - stackBase) + 1;
            popN(itemsToPop);
        }
        push(finalResult);
    }
    clearContinuation();

    return ok;
}

bool VM::processNativeDefaultParamDispatch(Value defaultValue)
{
#ifdef __EMSCRIPTEN__
    // Deferred-default/conversion resumption invokes the native OUTSIDE
    // callNativeFn, so its wasm no-park cover does not apply here; result
    // and native temporaries live in unscannable wasm locals until stored
    // back to the traced stack (see callNativeFn).
    SimpleMarkSweepGC::GCNoParkScope nativeCover;
#endif

    if (!thread->hasNativeDefaultParam())
        return true;
    auto& state = thread->currentNativeDefaultParam();

    // Store the result in the args buffer at the correct position
    size_t paramIdx = state.closureParamIndices[state.nextClosureIndex];
    size_t bufferIdx = paramIdx + (state.includeReceiver ? 1 : 0);
    state.argsBuffer[bufferIdx] = defaultValue;

    // Apply type conversion if needed
    const auto& params = state.funcType->func.value().params;
    if (params[paramIdx].has_value() && params[paramIdx]->type.has_value()) {
        auto vt = builtinToValueType(params[paramIdx]->type.value()->builtin);
        if (vt.has_value()) {
            bool strictConv = false;
            if (thread->frames.size() >= 1)
                strictConv = (thread->frames.end()-1)->strict;
            state.argsBuffer[bufferIdx] = toType(vt.value(), state.argsBuffer[bufferIdx], strictConv);
        }
    }

    // Move to next closure default
    state.nextClosureIndex++;

    // More closure defaults to evaluate?
    if (state.nextClosureIndex < state.closureParamIndices.size()) {
        size_t nextParamIdx = state.closureParamIndices[state.nextClosureIndex];
        auto it = state.paramDefaultFuncs.find(params[nextParamIdx]->nameHashCode);
        Value defFunc = it->second;
        Value defClosure = Value::closureVal(defFunc);

        // Check for captured variables (not allowed in default params)
        if (asClosure(defClosure)->upvalues.size() > 0) {
            auto paramName = params[nextParamIdx]->name;
            thread->popNativeDefaultParam();
            runtimeError("Captured variables in default parameter '" + toUTF8StdString(paramName) +
                        "' value expressions are not allowed.");
            return false;
        }

        // Push closure and call it using continuation mechanism
        push(defClosure);
        if (!call(asClosure(defClosure), CallSpec(0))) {
            thread->popNativeDefaultParam();
            clearContinuation();
            return false;
        }
        thread->frames.back().isContinuationCallback = true;
        if (thread->hasContinuation())
            thread->currentContinuation().callbackFrameDepth = thread->frames.size();
        return true;  // Continue with next closure frame
    }

    // All defaults evaluated — call the native function
    // Note: don't clearContinuation() here — processContinuationDispatch handles it
    NativeFn fn = state.nativeFunc;
    size_t actual = state.argsBuffer.size();
    Value* buf = state.argsBuffer.data();

    // Non-blocking resolution of future args indicated by mask
    if (state.resolveArgMask) {
        for (size_t i = 0; i < actual && state.resolveArgMask >> i; ++i) {
            if ((state.resolveArgMask & (1u << i)) && isFuture(buf[i])) {
                auto s = buf[i].tryResolveFuture();
                if (s == FutureStatus::Pending) {
                    thread->awaitedFuture = buf[i];
                    thread->popNativeDefaultParam();
                    runtimeError("Cannot await future in native function with deferred default params");
                    return false;
                }
                if (s == FutureStatus::Error) {
                    thread->popNativeDefaultParam();
                    return false;
                }
            }
        }
    }

    // For init methods (proc that returns void on ObjectInstance), the result should be the instance
    // Native init returns nil, but we want to leave the instance on the stack
    // Check if this is a proc (not func) - init is always a proc
    bool isInitMethod = state.includeReceiver &&
                        isObjectInstance(state.receiver) &&
                        state.funcType &&
                        state.funcType->func.has_value() &&
                        state.funcType->func.value().isProc;
    // args live in state.argsBuffer: pop the state only after the call.
    bool ok = finishDeferredNativeCall(fn, buf, actual, state.originalArgCount,
                                       isInitMethod, state.receiver);
    thread->popNativeDefaultParam();
    return ok;
}


bool VM::finishDeferredNativeCall(const NativeFn& fn, Value* args, size_t argc,
                                  size_t originalArgCount, bool isInitMethod,
                                  Value receiver)
{
    const size_t stackDepthBefore = static_cast<size_t>(thread->stackTop - thread->stack.begin());
    const size_t frameDepthBefore = thread->frames.size();
    thread->lastNativeCallRaised = false;

    Value result;
    // As in callNativeFn, a C++ exception becomes a catchable Roxal one -- but
    // raised AFTER the catch block, which only records the message. Running
    // the VM's unwinder inside the handler is what callNativeFn does, and the
    // emsdk 6.0.6 wasm backend (-fwasm-exceptions, -O3) compiled this handler
    // to `__cxa_begin_catch; unreachable` -- clang's IR still had the body --
    // so every such throw trapped in the browser.
    bool threw = false;
    std::string thrown;
    {
        struct DepthGuard {
            Thread* t;
            explicit DepthGuard(Thread* thread) : t(thread) { t->nativeCallDepth++; }
            ~DepthGuard() { t->nativeCallDepth--; }
        } depthGuard(thread.get());
        try {
            result = fn(*this, ArgsView{args, argc});
        } catch (std::exception& e) {
            threw = true;
            thrown = e.what();
        }
    }
    if (threw) {
        raiseException(Value::exceptionVal(Value::stringVal(toUnicodeString(thrown))));
        thread->exceptionJumpPending.store(false, std::memory_order_relaxed);
        thread->lastNativeCallRaised = true;
        return true;
    }

    // The native raised: the handler owns the stack now, and the call's
    // callee+args area was already popped by the unwind.
    const bool unwound =
        static_cast<size_t>(thread->stackTop - thread->stack.begin()) < stackDepthBefore
        || thread->frames.size() < frameDepthBefore;
    if (thread->exceptionJumpPending.load(std::memory_order_relaxed) || unwound) {
        thread->exceptionJumpPending.store(false, std::memory_order_relaxed);
        thread->lastNativeCallRaised = true;
        return true;
    }

    // A native can suspend on a wait (fileio's async=false parks the thread on
    // the I/O future): capture the result slot rather than store the native's
    // placeholder return, or the dangling suspension hijacks the NEXT native
    // call's result slot. Init methods are excluded: their result is the
    // receiver by construction, which the deferred-result machinery cannot
    // represent.
    auto& waitSusp = thread->waitSuspension;
    if (waitSusp.active() && !waitSusp.resultSlot && !isInitMethod) {
        waitSusp.resultSlot = &*(thread->stackTop - originalArgCount - 1);
        waitSusp.frameDepth = thread->frames.size();
        return true;
    }

    // Stack: [callee/receiver, <args>...] -- the result replaces the callee.
    *(thread->stackTop - originalArgCount - 1) = isInitMethod ? receiver : result;
    popN(originalArgCount);
    return true;
}


// Check if a future's promised type is assignable to the given target ValueType
// without needing resolution. Returns true if the future can pass through.
bool VM::isFutureAssignableTo(const Value& futureVal, ValueType targetVT)
{
    if (!isFuture(futureVal)) return false;
    auto* fut = asFuture(futureVal);
    if (!fut->promisedType) return false; // unknown → not assignable, must resolve

    auto promisedVT = builtinToValueType(fut->promisedType->builtin);
    if (!promisedVT.has_value()) return false;
    return promisedVT.value() == targetVT;
}

// Check if a future's promised type is assignable to the given target typespec
// (handles both builtin types and object/actor types with inheritance).
bool VM::isFutureAssignableTo(const Value& futureVal, const Value& targetTypeSpec)
{
    if (!isFuture(futureVal)) return false;
    auto* fut = asFuture(futureVal);
    if (!fut->promisedType) return false; // unknown → not assignable, must resolve

    if (!isTypeSpec(targetTypeSpec)) return false;
    ObjTypeSpec* ts = asTypeSpec(targetTypeSpec);

    // For builtin target types: check builtin type identity
    if (ts->typeValue != ValueType::Object && ts->typeValue != ValueType::Actor) {
        auto promisedVT = builtinToValueType(fut->promisedType->builtin);
        return promisedVT.has_value() && promisedVT.value() == ts->typeValue;
    }

    // For object/actor target types: check inheritance
    if ((fut->promisedType->builtin == type::BuiltinType::Object
         || fut->promisedType->builtin == type::BuiltinType::Actor)
        && fut->promisedType->obj.has_value() && isObjectType(targetTypeSpec)) {
        // Resolve the promised type name to an ObjObjectType for inheritance check
        auto& typeName = fut->promisedType->obj.value().name;
        if (!thread->frames.empty()) {
            auto moduleType = asFunction(asClosure(thread->frames.back().closure)->function)->moduleType;
            if (!moduleType.isNil()) {
                auto found = asModuleType(moduleType)->vars.load(typeName);
                if (found.has_value() && isObjectType(found.value()))
                    return isSubtypeOf(asObjectType(found.value()), asObjectType(targetTypeSpec));
            }
        }
    }

    return false;
}

namespace {

Value resolveCanonicalRuntimeObjectType(const Value& typeVal)
{
    if (!isObjectType(typeVal))
        return typeVal;

    ObjObjectType* objectType = asObjectType(typeVal);
    auto findPreferredModule = [&](const Value& moduleValue) -> Value {
        if (!isModuleType(moduleValue))
            return Value::nilVal();

        ObjModuleType* module = asModuleType(moduleValue);
        auto matchesModule = [&](const Value& candidate) -> Value {
            if (!isModuleType(candidate) || candidate.asObj() == moduleValue.asObj())
                return Value::nilVal();
            ObjModuleType* candidateModule = asModuleType(candidate);
            if (!module->fullName.isEmpty()) {
                if (candidateModule->fullName == module->fullName)
                    return candidate.strongRef();
                return Value::nilVal();
            }
            if (candidateModule->name == module->name)
                return candidate.strongRef();
            return Value::nilVal();
        };

        Value builtin = VM::instance().getBuiltinModuleType(module->name);
        Value matched = matchesModule(builtin);
        if (matched.isNonNil())
            return matched;

        if (!module->fullName.isEmpty()) {
            auto globalByFull = VM::instance().loadGlobal(module->fullName);
            if (globalByFull.has_value()) {
                matched = matchesModule(globalByFull.value());
                if (matched.isNonNil())
                    return matched;
            }
        }

        auto globalByName = VM::instance().loadGlobal(module->name);
        if (globalByName.has_value()) {
            matched = matchesModule(globalByName.value());
            if (matched.isNonNil())
                return matched;
        }

        for (const Value& candidate : ObjModuleType::allModules.get()) {
            matched = matchesModule(candidate);
            if (matched.isNonNil())
                return matched;
        }

        return moduleValue.strongRef();
    };

    auto tryModule = [&](const Value& moduleValue) -> Value {
        Value preferredModule = findPreferredModule(moduleValue);
        if (isModuleType(preferredModule)) {
            auto found = asModuleType(preferredModule)->vars.load(objectType->name);
            if (found.has_value() && isObjectType(found.value()))
                return found.value().strongRef();
        }

        if (isModuleType(moduleValue)) {
            auto found = asModuleType(moduleValue)->vars.load(objectType->name);
            if (found.has_value() && isObjectType(found.value()))
                return found.value().strongRef();
        }
        return Value::nilVal();
    };

    for (const auto& [_, methodSet] : objectType->methods) {
        for (const auto& method : methodSet.overloads) {
            if (!isClosure(method.closure))
                continue;
            Value resolved = tryModule(asFunction(asClosure(method.closure)->function)->moduleType.strongRef());
            if (resolved.isNonNil())
                return resolved;
        }
    }

    for (const Value& modVal : ObjModuleType::allModules.get()) {
        Value resolved = tryModule(modVal.strongRef());
        if (resolved.isNonNil())
            return resolved;
    }

    return typeVal;
}

bool isCompatibleRuntimeObjectArg(const Value& slot, const Value& expectedType)
{
    if (slot.is(expectedType))
        return true;
    // nil is compatible with any object/actor target — reference-identity types
    // accept nil as the natural absence-of-value.
    if (slot.isNil())
        return true;
    if (!isObjectType(expectedType))
        return false;

    Value slotType = Value::nilVal();
    if (isObjectInstance(slot))
        slotType = asObjectInstance(slot)->instanceType;
    else if (isActorInstance(slot))
        slotType = asActorInstance(slot)->instanceType;
    else
        return false;

    slotType = resolveCanonicalRuntimeObjectType(slotType);
    if (!isObjectType(slotType))
        return false;

    return isSubtypeOf(asObjectType(slotType), asObjectType(expectedType));
}

} // namespace

bool VM::needsAsyncConversion(const Value& val, ptr<type::Type> paramType, bool strictCtx)
{
    if (!paramType)
        return false;

    // Futures with matching promised type pass through — no conversion needed
    if (isFuture(val)) {
        auto vt = builtinToValueType(paramType->builtin);
        if (vt.has_value() && isFutureAssignableTo(val, vt.value()))
            return false;
        // For non-matching futures: they'll need resolution first, then possibly
        // async conversion. But the resolution itself is handled by marshalArgs/toType.
        // We only flag async conversion if the resolved value would need it,
        // which we can't know until resolution. For now, don't flag — let marshalArgs
        // resolve and toType convert synchronously.
        return false;
    }

    auto vt = builtinToValueType(paramType->builtin);

    // Object/Actor target type: check for constructor auto-conversion
    if (paramType->builtin == type::BuiltinType::Object
        || paramType->builtin == type::BuiltinType::Actor) {
        if (!paramType->obj.has_value())
            return false;
        // Look up the target type in module variables
        auto& typeName = paramType->obj.value().name;
        Value typeVal = Value::nilVal();
        if (!thread->frames.empty()) {
            auto moduleType = asFunction(asClosure(thread->frames.back().closure)->function)->moduleType;
            if (!moduleType.isNil()) {
                auto found = asModuleType(moduleType)->vars.load(typeName);
                if (found.has_value())
                    typeVal = found.value();
            }
        }
        if (typeVal.isNil() || !isTypeSpec(typeVal))
            return false;
        // If value already matches, no conversion needed
        if (isCompatibleRuntimeObjectArg(val, typeVal))
            return false;
        // Check if constructor auto-conversion is possible
        return canConvertToType(val, typeVal, true);
    }

    // Builtin target type: check if source is object/actor with conversion operator
    if (vt.has_value() && (isObjectInstance(val) || isActorInstance(val))) {
        Value instType = isObjectInstance(val)
            ? asObjectInstance(val)->instanceType
            : asActorInstance(val)->instanceType;
        ustring convName = ustring("operator->") + toUnicodeString(to_string(vt.value()));
        int32_t convHash = convName.hashCode();
        Value closure = findConversionMethod(instType, convHash, /*implicitCall=*/true);
        return !closure.isNil();
    }

    return false;
}


bool VM::pushParamConversionFrame(const Value& val, ptr<type::Type> paramType, bool strictCtx)
{
    auto vt = builtinToValueType(paramType->builtin);

    // User-defined conversion operator (object/actor → builtin)
    if (vt.has_value() && (isObjectInstance(val) || isActorInstance(val))) {
        Value instType = isObjectInstance(val)
            ? asObjectInstance(val)->instanceType
            : asActorInstance(val)->instanceType;
        ustring convName = ustring("operator->") + toUnicodeString(to_string(vt.value()));
        int32_t convHash = convName.hashCode();
        Value closure = findConversionMethod(instType, convHash, /*implicitCall=*/true);
        if (!closure.isNil()) {
            thread->conversionInProgress.push_back({val, thread->frames.size()});
            push(val); // push as receiver for method call
            if (!call(asClosure(closure), CallSpec(0)))
                return false;
            thread->frames.back().isContinuationCallback = true;
            if (thread->hasContinuation())
                thread->currentContinuation().callbackFrameDepth = thread->frames.size();
            return true;
        }
    }

    // Constructor auto-conversion (for object/actor target types)
    if (paramType->builtin == type::BuiltinType::Object
        || paramType->builtin == type::BuiltinType::Actor) {
        if (paramType->obj.has_value()) {
            auto& typeName = paramType->obj.value().name;
            Value typeVal = Value::nilVal();
            if (!thread->frames.empty()) {
                auto moduleType = asFunction(asClosure(thread->frames.back().closure)->function)->moduleType;
                if (!moduleType.isNil()) {
                    auto found = asModuleType(moduleType)->vars.load(typeName);
                    if (found.has_value())
                        typeVal = found.value();
                }
            }
            if (!typeVal.isNil() && isTypeSpec(typeVal)) {
                // Try constructor auto-conversion first
                ObjObjectType* targetType = asObjectType(typeVal);
                // Look for any single-arg implicit init in the target type's
                // overload set (or its supertype chain).
                ObjObjectType* tInit = targetType;
                bool hasImplicitInit = false;
                while (tInit && !hasImplicitInit) {
                    auto it = tInit->methods.find(asStringObj(initString)->hash);
                    if (it != tInit->methods.end()) {
                        for (const auto& m : it->second.overloads) {
                            if (!isClosure(m.closure)) continue;
                            auto* fn = asFunction(asClosure(m.closure)->function);
                            if (fn->arity == 1 &&
                                ast::hasModifier(fn->methodModifiers, ast::MethodModifier::Implicit)) {
                                hasImplicitInit = true;
                                break;
                            }
                        }
                        // init declared at this level shadows any in supertypes
                        break;
                    }
                    tInit = tInit->superType.isNil() ? nullptr : asObjectType(tInit->superType);
                }
                if (hasImplicitInit) {
                    push(typeVal);  // callee (type constructor)
                    push(val);     // argument
                    if (!callValue(typeVal, CallSpec(1)))
                        return false;
                    thread->frames.back().isContinuationCallback = true;
                    if (thread->hasContinuation())
                        thread->currentContinuation().callbackFrameDepth = thread->frames.size();
                    return true;
                }

                // Fall through: try conversion operator on source (object → object)
                if (isObjectInstance(val) || isActorInstance(val)) {
                    Value instType = isObjectInstance(val)
                        ? asObjectInstance(val)->instanceType
                        : asActorInstance(val)->instanceType;
                    ustring convName = ustring("operator->") + targetType->name;
                    int32_t convHash = convName.hashCode();
                    Value closure = findConversionMethod(instType, convHash, /*implicitCall=*/true);
                    if (!closure.isNil()) {
                        thread->conversionInProgress.push_back({val, thread->frames.size()});
                        push(val); // push as receiver for method call
                        if (!call(asClosure(closure), CallSpec(0)))
                            return false;
                        thread->frames.back().isContinuationCallback = true;
                        if (thread->hasContinuation())
                            thread->currentContinuation().callbackFrameDepth = thread->frames.size();
                        return true;
                    }
                }
            }
        }
    }

    return false;
}


bool VM::processNativeParamConversion(Value convertedValue)
{
#ifdef __EMSCRIPTEN__
    SimpleMarkSweepGC::GCNoParkScope nativeCover;   // see processNativeDefaultParamDispatch
#endif
    if (!thread->hasNativeParamConversion())
        return true;
    auto& state = thread->currentNativeParamConversion();

    // Store the converted value in the args buffer
    size_t paramIdx = state.conversionParamIndices[state.nextConversionIndex];
    size_t bufferIdx = paramIdx + (state.includeReceiver ? 1 : 0);
    state.argsBuffer[bufferIdx] = convertedValue;

    // Clean up conversion recursion guard
    auto& guards = thread->conversionInProgress;
    if (!guards.empty()) {
        guards.erase(
            std::remove_if(guards.begin(), guards.end(),
                [&](const Thread::ConversionGuard& g) {
                    return thread->frames.size() <= g.frameDepth;
                }),
            guards.end());
    }

    // Move to next conversion
    state.nextConversionIndex++;

    // More conversions to do?
    if (state.nextConversionIndex < state.conversionParamIndices.size()) {
        size_t nextParamIdx = state.conversionParamIndices[state.nextConversionIndex];
        size_t nextBufIdx = nextParamIdx + (state.includeReceiver ? 1 : 0);
        const auto& params = state.funcType->func.value().params;
        Value val = state.argsBuffer[nextBufIdx];
        bool nativeStrict = !thread->frames.empty() && (thread->frames.end()-1)->strict;
        if (!pushParamConversionFrame(val, params[nextParamIdx]->type.value(), nativeStrict)) {
            thread->popNativeParamConversion();
            clearContinuation();
            runtimeError("Failed to convert parameter for native function call");
            return false;
        }
        return true;  // Continue with next conversion frame
    }

    // All conversions done — call the native function
    // Note: don't clearContinuation() here — processContinuationDispatch handles it
    NativeFn fn = state.nativeFunc;
    size_t actual = state.argsBuffer.size();
    Value* buf = state.argsBuffer.data();

    // Non-blocking resolution of future args
    if (state.resolveArgMask) {
        for (size_t i = 0; i < actual && state.resolveArgMask >> i; ++i) {
            if ((state.resolveArgMask & (1u << i)) && isFuture(buf[i])) {
                auto s = buf[i].tryResolveFuture();
                if (s == FutureStatus::Pending) {
                    thread->awaitedFuture = buf[i];
                    thread->popNativeParamConversion();
                    runtimeError("Cannot await future in native function with deferred param conversion");
                    return false;
                }
                if (s == FutureStatus::Error) {
                    thread->popNativeParamConversion();
                    return false;
                }
            }
        }
    }

    // Check if this is an init method (proc returning instance)
    bool isInitMethod = state.includeReceiver &&
                        isObjectInstance(state.receiver) &&
                        state.funcType &&
                        state.funcType->func.has_value() &&
                        state.funcType->func.value().isProc;
    // args live in state.argsBuffer: pop the state only after the call.
    bool ok = finishDeferredNativeCall(fn, buf, actual, state.originalArgCount,
                                       isInitMethod, state.receiver);
    thread->popNativeParamConversion();
    return ok;
}


bool VM::processClosureParamConversion(Value convertedValue)
{
    if (!thread->hasClosureParamConversion())
        return true;

    auto& state = thread->currentClosureParamConversion();

    // Store the converted value directly into the target frame's param slot
    size_t paramIdx = state.conversionParamIndices[state.nextConversionIndex];

    // Find the target frame by depth
    if (thread->frames.size() < state.targetFrameDepth) {
        thread->popClosureParamConversion();
        runtimeError("Closure param conversion: target frame no longer exists");
        return false;
    }
    auto targetFrame = thread->frames.begin() + (state.targetFrameDepth - 1);
    *(targetFrame->slots + 1 + paramIdx) = convertedValue;

    // Clean up conversion recursion guard
    auto& guards = thread->conversionInProgress;
    if (!guards.empty()) {
        guards.erase(
            std::remove_if(guards.begin(), guards.end(),
                [&](const Thread::ConversionGuard& g) {
                    return thread->frames.size() <= g.frameDepth;
                }),
            guards.end());
    }

    // Move to next conversion
    state.nextConversionIndex++;

    // More conversions to do?
    if (state.nextConversionIndex < state.conversionParamIndices.size()) {
        size_t nextIdx = state.conversionParamIndices[state.nextConversionIndex];
        Value& nextSlot = *(targetFrame->slots + 1 + nextIdx);
        auto& params = state.funcType->func.value().params;
        bool strictCtx = targetFrame->callerStrict;
        if (!pushParamConversionFrame(nextSlot, params[nextIdx]->type.value(), strictCtx)) {
            thread->popClosureParamConversion();
            runtimeError("Failed to convert parameter for function call");
            return false;
        }
        return true;  // Continue with next conversion frame
    }

    // All conversions done — freeze const params before function body executes
    {
        auto& params = state.funcType->func.value().params;
        for (size_t pi = 0; pi < params.size(); ++pi) {
            if (!params[pi].has_value() || !params[pi]->type.has_value())
                continue;
            if (params[pi]->type.value()->isConst) {
                Value& slot = *(targetFrame->slots + 1 + pi);
                if (isSignal(slot)) continue; // signals are never frozen
                slot = createFrozenSnapshot(slot);
            }
        }
    }

    thread->popClosureParamConversion();
    return true;
}


void VM::unwindFrame()
{
    auto f = thread->frames.back();
    // If an event handler frame is being unwound (e.g. by raiseException),
    // clear the dispatch state so the event dispatch machinery does not
    // attempt to invoke the next handler for the same event.
    if (f.isEventHandler && thread->eventDispatch.active) {
        thread->eventDispatch.active = false;
        thread->eventHandlerJustReturned = false;
    }
    // The bottom frame of an activation started above a waiting one (an
    // event handler, a re-entrant invoke): the wait state set aside for it
    // comes back as it goes, exactly as when it returns.
    if (f.isEventHandler || f.unwindOnReturn)
        thread->restoreWaitStateOwnedBy(thread->frames.size() - 1);
    if (f.isEventHandler)
        inDataflowBody_ = thread->eventDispatch.interruptedDataflowBody;
    // A constructor's setter frame unwound by an exception: the construction
    // will not complete, so cancel its pending cleanup -- otherwise, once
    // the frame stack is back at the constructing frame's depth (where a
    // handler may have caught the exception), the cleanup would pop the
    // caught exception and push the half-built instance in its place.
    if (f.isConstructorSetter && thread->pendingSetterCount > 0) {
        thread->pendingSetterCount = 0;
        thread->pendingConstructorInstance = Value::nilVal();
    }
    // If a continuation callback frame is being unwound, clear the continuation state
    // and clean up the original method call's stack area (receiver + args)
    if (f.isContinuationCallback && thread->hasContinuation()) {
        auto& cont = thread->currentContinuation();
        if (cont.resultSlotIndex >= 0) {
            // The original method call's args are below this frame's slots.
            // We need to mark them for cleanup. We can't pop them now (frame's stack
            // area hasn't been popped yet), so we adjust the frame's slots pointer
            // to include the original args. This way, the normal unwinding will
            // pop everything including the original args.
            // Calculate: slots should be at resultSlot (to include receiver)
            f.slots = &*(thread->stack.begin() + cont.resultSlotIndex);
        }
        clearContinuation();
    } else if (f.isContinuationCallback && thread->hasClosureParamConversion()) {
        thread->popClosureParamConversion();
    }
    closeUpvalues(f.slots);
    size_t popCount = &(*thread->stackTop) - f.slots;
    for(size_t i = 0; i < popCount; i++) pop();
    thread->popFrame();
}

// Fatal-error debugger stop.  With the stop-on-fatal policy armed and this
// thread eligible (never RT/GC-yield slices or bounded dataflow eval
// sections), publish an Exception stop carrying `description` and PARK
// until released.  Competing-stop policy: the earlier stop wins -- this
// thread joins it -- and the exception stop is retried on release, so the
// user sees the failure as its own stop right after continuing; bounded
// retries, then the normal teardown proceeds.
void VM::debugFatalStopIfArmed(const std::string& description,
                               Chunk* chunk, size_t instruction)
{
    auto& coord = stopCoordinator();
    if (!coord.stopOnFatal() || !thread
        || thread->dataflowEvalDepth != 0
        || thread->debugExcluded.load(std::memory_order_relaxed)
        || SimpleMarkSweepGC::inGCYieldSectionOnThisThread()
        || thread->rtYieldOnGC)
        return;
    coord.ensureWorker();
    int32_t stmtIdx = -1;
    if (chunk && chunk->debugInfo)
        stmtIdx = debugLocateStatement(*chunk->debugInfo, uint32_t(instruction));
    for (int attempt = 0; attempt < 3; ++attempt) {
        const bool began = coord.tryBeginAsyncStop(
            DebugStopReason::Exception, thread->id(),
            stmtIdx >= 0 ? static_cast<const void*>(chunk) : nullptr,
            stmtIdx >= 0 ? uint32_t(stmtIdx) : 0,
            /*canNotify=*/true, description);
        if (began) {
            coord.ackAndPark(*thread);
            return;
        }
        if (!debugStopRequested())
            return;   // backoff refusal with no stop pending: give up
        coord.ackAndPark(*thread);   // join the earlier stop; retry on release
        if (!coord.stopOnFatal())
            return;   // policy disarmed while we were parked
    }
}

// Unwind to the innermost exception handler (the single shared unwinder
// behind OpCode::Throw and raiseException -- the two previously
// hand-copied loops).  Normalizes the value to an ObjException and
// captures the stack trace if absent.  Returns true when a handler was
// entered (frames/ip/stack adjusted; a dispatch-loop caller must refresh
// its cached frame iterator); false when the exception was uncaught -- then
// it was forwarded through the actor return future, or surfaced via
// runtimeError() -- and this thread's frames are gone either way.
bool VM::unwindToExceptionHandler(Value& exc)
{
    if (!isException(exc))
        exc = Value::exceptionVal(exc);
    ObjException* exObj = asException(exc);
    if (exObj->stackTrace.isNil())
        exObj->stackTrace = captureStacktrace();

    // Provably-uncaught check: with NO handler entry anywhere on the
    // stack, unwinding would destroy every frame before the empty-frames
    // branch below reports the failure -- so the debugger stop must happen
    // HERE, at the raise site with the stack intact.  A typed handler that
    // rethrows re-enters this function with fewer handlers and eventually
    // satisfies this check: the stop lands at the final rethrow.
    // Forwarded actor exceptions are exempt -- the awaiting side may catch
    // them.
    {
        const bool willForward =
            thread && thread->isActorThread() && thread->currentActorCall.isNonNil();
        if (!willForward && thread && !thread->frames.empty()
            && stopCoordinator().stopOnFatal()) {
            // Only frames of THIS activation can catch it: the scan stops at
            // the frame a native entered, and at an event handler's frame
            // (see the boundaries in the loop below).
            bool anyHandler = false;
            for (auto it = thread->frames.rbegin(); it != thread->frames.rend(); ++it) {
                if (!it->exceptionHandlers.empty()) { anyHandler = true; break; }
                if (it->unwindOnReturn || it->isEventHandler) break;
            }
            if (!anyHandler && fatalDeferrable()) {
                // A thread driven in real-time slices cannot park: the
                // uncaught exception is reported now, at the raise site, and
                // held back for the debugger with the frames intact (or, if
                // it cannot be held, torn down as usual) -- uncaught either way.
                runtimeError("Uncaught exception: " + objExceptionToString(asException(exc)));
                return false;
            }
            if (!anyHandler) {
                auto frame = thread->frames.end() - 1;
                Chunk* ch = asFunction(asClosure(frame->closure)->function)->chunk.get();
                const size_t instr = frame->ip > ch->code.begin()
                    ? size_t(frame->ip - ch->code.begin() - 1) : 0;
                debugFatalStopIfArmed(
                    "Uncaught exception: " + objExceptionToString(asException(exc)),
                    ch, instr);
            }
        }
    }

    // An exception that leaves an event handler's frame is uncaught: the
    // frames beneath are the code the handler interrupted, which neither
    // called it nor emitted its event, so none of their `except` clauses is
    // a candidate -- which one happened to be open when the event arrived is
    // an accident of timing.  The unwind carries on as for any exception
    // nothing catches, to whichever end comes first below: the frame a
    // native entered, or the bottom of the thread.
    bool leftEventHandler = false;

    while (true) {
        if (thread->frames.empty()) {
            // Stash the exception so the actor return path can forward it
            // through the actor's return future (wait(for=fut), allof/anyof
            // etc. observe and re-raise on the awaiting thread).  Inside an
            // actor call, do NOT set the global IntrRuntimeError bit -- that
            // would abort all threads, defeating cross-actor propagation.
            thread->pendingUncaughtException = exc;
            const bool willForward =
                thread->isActorThread() && thread->currentActorCall.isNonNil();
            if (!willForward)
                runtimeError("Uncaught exception: "
                             + objExceptionToString(asException(exc)));
            else
                resetStack();
            return false;
        }
        auto& cf = thread->frames.back();
        if (!leftEventHandler && !cf.exceptionHandlers.empty()) {
            auto h = cf.exceptionHandlers.back();
            cf.exceptionHandlers.pop_back();
            while (thread->frames.size() > h.frameDepth)
                unwindFrame();
            auto frame = thread->frames.end() - 1;
            frame->ip = h.handlerIp;
            while (thread->stackTop - thread->stack.begin() > h.stackDepth)
                pop();
            push(exc);
            return true;
        }
        // The frame a native entered (invokeClosure / invokeMethod) is the
        // bottom of THIS execution.  Beneath it lie the invoker's frames, and
        // between the two runs native code -- the engine's evaluation loop, a
        // signal's set() -- that an unwind cannot pass through: continuing
        // would discard frames whose native callers are still on the C stack,
        // or resume a handler in them from inside this nested execute().  (On
        // the dataflow engine's actor thread nothing beneath is a caller at
        // all: its native run() loop is the actor call, and the exception
        // used to be taken for that call's, stashed for an awaiter that never
        // comes, and its stack reset under the running loop.)  Uncaught here
        // is uncaught by the invocation: report it and fail its domain, as an
        // uncaught exception fails a program, and leave the invoker's frames
        // for the invoker -- whose invokeClosure returns RuntimeError.
        if (cf.unwindOnReturn) {
            unwindFrame();
            reportUncaughtInInvocation("Uncaught exception: "
                                       + objExceptionToString(asException(exc)));
            return false;
        }
        if (cf.isEventHandler)
            leftEventHandler = true;
        unwindFrame();
    }
}

void VM::reportUncaughtInInvocation(const std::string& message)
{
    // runtimeError() without its resetStack(): the thread's remaining frames
    // and stack belong to the invoker and stay intact.
    {
        ExecutionDomain& d = *domainForThisThread();
        std::lock_guard<std::mutex> lock(d.errorMutex);
        d.errorMessage = message;
    }
    setRuntimeErrorFlag();
    threads.apply([](const std::pair<const uint64_t, ptr<Thread>>& entry){
        if (entry.second)
            entry.second->wake();
    });
    OutputEventView event;
    event.kind = OutputKind::Diagnostic;
    event.severity = OutputSeverity::Error;
    event.channel = "stderr";
    event.category = "runtime";
    const std::string text = "error: " + message;
    event.text = text;
    event.flush = true;
    emitOutput(event, OutputDelivery::LocalAndCallRoute);
}

void VM::raiseException(Value exc)
{
    if (thread && thread->nativeCallDepth > 0)
        thread->exceptionJumpPending.store(true, std::memory_order_relaxed);

    // A suspended sys.wait() must be abandoned once control transfers via an
    // exception handler; its saved stack cleanup info is no longer valid after
    // the exception rewind.
    if (thread && thread->waitSuspension.active()) {
        thread->waitSuspension.clear();
        thread->pendingWaitFor = Value::nilVal();
        thread->awaitedFuture = Value::nilVal();
        thread->threadSleep = false;
    }

    unwindToExceptionHandler(exc);
}


void VM::raiseZeroDivisionError(const char* msg)
{
    Value exType = globals.load(toUnicodeString("ZeroDivisionError")).value();
    raiseException(Value::exceptionVal(Value::stringVal(toUnicodeString(msg)), exType));
}


void VM::resetStack()
{
    if (!thread) return;
    // Close every upvalue still open over this stack BEFORE it is cleared: a
    // closure that captured a local of a frame being discarded here (a line
    // that was interrupted or failed, its handlers stored in the session)
    // must keep the captured value, exactly as if the frame had returned --
    // dropping the list unclosed would leave it reading whatever later
    // occupies the slot.  Bounded, allocation-free; a no-op when nothing is
    // open, which is every call on a stack that was already empty.
    if (!thread->openUpvalues.empty() && !thread->stack.empty())
        closeUpvalues(thread->stack.data());
    thread->stack.clear();
    thread->stack.resize(stackLimit);
    thread->stackTop = thread->stack.begin();

    thread->frames.clear();
    thread->frames.reserve(callFrameLimit);
    // No frame left to be waiting on anything, or to resume a wait set aside
    thread->resetWaitState();
    thread->savedWaitStates.clear();
    thread->pendingSetterCount = 0;   // no frame left for a pending constructor
    thread->pendingConstructorInstance = Value::nilVal();
    thread->frameStart = false;
    thread->openUpvalues.clear();
}








void VM::freeObjects()
{
    // Reclamation (collector role only): the dedicated collector thread
    // between/after collections, an inline-electing thread's post-collection
    // tail, or the shutdown path once the collector is stopped.  The mutex
    // serializes those role handoffs; mutators never call this.
    //
    // Batch discipline: dropReferences() on EVERY object in a drained batch
    // before any destructor runs, so a destructor observing a sibling from
    // the same garbage cycle sees a consistent, fully dropped object.
    // Children that hit zero during a batch land on the retire queue and
    // form the next batch.
    std::lock_guard<std::mutex> drainLock(freeObjectsMutex_);

    auto& gc = SimpleMarkSweepGC::instance();
    // Publish the reclamation window: in inline-collection builds a
    // self-electing mutator may be marking concurrently on another thread.
    struct ReclaimWindow {
        SimpleMarkSweepGC& g;
        explicit ReclaimWindow(SimpleMarkSweepGC& gc) : g(gc) { g.reclaimBegin(); }
        ~ReclaimWindow() { g.reclaimEnd(); }
    } reclaimWindow{gc};
    while (true) {
        std::vector<Obj*> pending = gc.drainRetiredObjects();
        if (pending.empty()) {
            break;
        }

        for (Obj* obj : pending) {
            if (obj) {
#ifdef ROXAL_GC_FORENSICS
                if (obj->control) {
                    ROXAL_FORENSIC_CHECK(obj->control, "freeObjects/preDrop");
                    const std::uint32_t n =
                        obj->control->dropCount.fetch_add(1, std::memory_order_relaxed) + 1;
                    if (n > 1)
                        roxalForensicViolation(obj->control, "DOUBLE dropReferences (inline+queued)");
                }
#endif
#ifdef ROXAL_GC_FORENSICS
                roxalForensicDropCtx() = { obj, static_cast<std::uint8_t>(obj->type) };
#endif
                obj->dropReferencesOnce();
#ifdef ROXAL_GC_FORENSICS
                if (roxalForensicOn(ROXAL_FC_DRAINLOG))
                    roxalForensicNoteDestroyed(static_cast<unsigned>(obj->type));
                roxalForensicDropCtx() = { nullptr, 0 };
#endif
            }
        }

        // Batch memory hold: dropReferences() severs the OBJ-graph edges,
        // but Values hidden in native state (a promise's stored result, a
        // signal's buffered history, ...) are only released by DESTRUCTORS
        // -- order-dependently within the batch.  Holding one extra weak
        // ref on every block keeps the memory of already-destructed batch
        // members valid, so a destructor-time decRef on a sibling is a
        // benign no-op (collecting is set) instead of a use-after-free.
        // Blocks free in the release pass below (or later, for
        // actor-routed instances, when the lifecycle's delObj drops the
        // last weak ref).
        std::vector<ObjControl*> batchControls;
        batchControls.reserve(pending.size());
#ifdef ROXAL_GC_FORENSICS
        // Capture type and block size while the objects are still intact: the
        // batch release below runs after their destructors, and quarantine
        // needs both. (Without this the quarantine silently covered NOTHING in
        // the sweep path -- the batch weak hold means delObj never takes its
        // last-weak-ref branch, so its quarantine hook cannot fire.)
        std::vector<std::pair<unsigned, std::size_t>> batchMeta;
        batchMeta.reserve(pending.size());
#endif
        for (Obj* obj : pending) {
            if (obj && obj->control) {
                obj->control->weak.fetch_add(1, std::memory_order_relaxed);
                batchControls.push_back(obj->control);
#ifdef ROXAL_GC_FORENSICS
                batchMeta.emplace_back(static_cast<unsigned>(obj->type),
                                       static_cast<std::size_t>(obj->control->allocationSize));
#endif
            }
        }

        for (Obj* obj : pending) {
            if (!obj) {
                continue;
            }

            if (obj->type == ObjType::Actor) {
                // Two-stage actor finalization: the reclaimer NEVER joins.
                // The lifecycle thread joins the worker, then destroys the
                // instance (its references were dropped in this batch, same
                // as the previous inline-finalize semantics).
                ThreadManager::instance().enqueueActorFinalize(
                    static_cast<ActorInstance*>(obj));
                continue;
            }

            // ROXAL_GC_QUARANTINE=1 (debug): wipe + leak instead of freeing.
            // Any stale access to a swept object then faults deterministically
            // on the 0xEF pattern WITH THE ACCESSOR'S STACK, under unmodified
            // allocator timing (ASan/MALLOC_CHECK perturb the repro away).
            static const bool gcQuarantine = [] {
                const char* v = std::getenv("ROXAL_GC_QUARANTINE");
                return v && *v && *v != '0';
            }();
            if (gcQuarantine) {
                if (ObjControl* ctrl = obj->control) {
                    SimpleMarkSweepGC::instance().unregisterAllocation(ctrl);
                    obj->~Obj();
                    char* base = reinterpret_cast<char*>(ctrl);
                    char* end = base + ctrl->allocationSize;
                    char* op = reinterpret_cast<char*>(obj);
                    if (op > base && op < end) {
                        std::memset(op, 0xEF, static_cast<size_t>(end - op));
                    }
                }
                continue;
            }

            delObj(obj);
        }

        // Release the batch memory holds: blocks whose last weak ref this
        // is free here, after EVERY destructor in the batch has run.
        // (Controls were captured before destruction: the obj->control
        // field does not survive quarantine wipes.)
#ifdef ROXAL_GC_FORENSICS
        // Everything in this batch is now destructed: any later touch of one
        // of these control blocks is a use-after-death, and the check at the
        // touching site will report it with that thread's stack.
        if (roxalForensicOn(ROXAL_FC_POISON)) {
            for (ObjControl* ctrl : batchControls) {
                if (ctrl) ctrl->forensicMagic.store(ObjControl::kMagicDropped,
                                                    std::memory_order_relaxed);
            }
        }
#endif
        for (std::size_t i = 0; i < batchControls.size(); ++i) {
            ObjControl* ctrl = batchControls[i];
            // Same release + acquire-on-zero death protocol as Obj::decWeak:
            // other threads' weak releases must be visible before the free.
            if (ctrl->weak.fetch_sub(1, refReleaseOrder) == 1) {
                std::atomic_thread_fence(std::memory_order_acquire);
#ifdef ROXAL_GC_FORENSICS
                // THIS is the sweep's real free site -- quarantine must hook
                // here, not only in delObj.
                if (i < batchMeta.size() &&
                    roxalForensicQuarantine(ctrl, batchMeta[i].first, batchMeta[i].second))
                    continue;   // quarantine owns the block
#endif
                delete[] reinterpret_cast<char*>(ctrl);
            }
        }
    }

#ifdef ROXAL_GC_FORENSICS
    // ...and after the drain, which is where the fault surfaces.
    roxalForensicHeapCheck("after reclaim drain");
#endif

    if (thread) {
        thread->pruneEventRegistrations();
    }
}

void VM::cleanupWeakRegistries()
{
    purgeDeadInternedStrings();

    // Prune EVERY live thread's event registrations via the complete
    // ThreadManager index.  Runs inside a collection (world stopped);
    // critically, this covers the script/main thread even though the
    // collection executes on the collector thread.
    ThreadManager::instance().forEachThread([](Thread& t) {
        t.pruneEventRegistrations();
    });
}


void VM::outputAllocatedObjs()
{
    #ifdef DEBUG_TRACE_MEMORY
    if (Obj::allocatedObjs.size()>0) {
        std::cout << "== allocated Objs (" << Obj::allocatedObjs.size() << ") ==" << std::endl;
        std::cout << std::hex;
        for(const auto& p : Obj::allocatedObjs.get()) {
            std::cout << "  " << uint64_t(p.first);
            if (!p.second.empty()) std::cout << " " << p.second;
            std::cout << " " << objTypeName(p.first) << std::endl;
        }
        std::cout << std::dec;
    }
    #endif
}


void VM::concatenate()
{
    #ifdef DEBUG_BUILD
        if (!isString(peek(1)))
            throw std::runtime_error("concatenate called with non-String LHS");
    #endif

    Value rhs { peek(0) };
    Value lhs { peek(1) };

    ustring lhsString { asUString(lhs) };
    ustring rhsString {};

    if (!isString(rhs)) {
        // convert RHS to a string
        // TODO: use canonical type -> string conversion using unicode instead
        //  of 'internal' toString()
        rhsString = toUnicodeString(toString(rhs));
    }
    else
        rhsString = asUString(rhs);

    ustring combined { lhsString + rhsString };
    pop();
    pop();
    push( Value::stringVal(combined) );
}


void VM::reportStackOverflow()
{
    size_t frameCount = thread ? thread->frames.size() : 0;
    size_t stackDepth = 0;
    if (thread) {
        stackDepth = static_cast<size_t>(thread->stackTop - thread->stack.begin());
    }

    std::string message {
        "Stack overflow (call frames: " + std::to_string(frameCount) + "/" +
        std::to_string(callFrameLimit) + ", stack depth: " +
        std::to_string(stackDepth) + "/" + std::to_string(stackLimit) + ")."
    };

    runtimeError(message);
}


VM::SourceLocation VM::currentSourceLocation() const
{
    SourceLocation loc;
    if (!thread || thread->frames.empty())
        return loc;
    const CallFrame& frame = thread->frames.back();
    auto chunk = asFunction(asClosure(frame.closure)->function)->chunk;
    size_t instruction = 0;
    if (frame.ip > chunk->code.begin())
        instruction = frame.ip - chunk->code.begin() - 1;
    loc.line = size_t(std::max(0, chunk->getLine(instruction)));
    loc.col  = size_t(std::max(0, chunk->getColumn(instruction)));
    loc.name = toUTF8StdString(chunk->sourceName);
    return loc;
}

std::string VM::takeRuntimeErrorMessage()
{
    ExecutionDomain& d = *domainForThisThread();
    std::lock_guard<std::mutex> lock(d.errorMutex);
    return std::move(d.errorMessage);
}

void VM::runtimeError(const std::string& format, ...)
{
    // An error already held back for the debugger on this thread (see
    // deferFatalForDebugger): the run is failing with that one; a second
    // report from the same unwinding is dropped.
    if (thread && thread->deferredFatal.active)
        return;
    // NOTE: the error flag + wakes are published AFTER the (optional)
    // debugger exception stop below -- publishing the flag first would
    // start terminating other threads before the world can be frozen for
    // inspection.  With no debugger attached the flag is set a few
    // microseconds later; nothing observes the difference.
    auto publishErrorAndWake = [this] { publishRuntimeErrorAndWake(); };

    va_list args;
    va_start(args, format);
    va_list countArgs;
    va_copy(countArgs, args);
    const int required = std::vsnprintf(nullptr, 0, format.c_str(), countArgs);
    va_end(countArgs);
    std::string message;
    if (required < 0) {
        message = format;
    } else {
        std::vector<char> buffer(static_cast<std::size_t>(required) + 1);
        std::vsnprintf(buffer.data(), buffer.size(), format.c_str(), args);
        message.assign(buffer.data(), static_cast<std::size_t>(required));
    }
    va_end(args);
    {
        // Retained on the raising thread's DOMAIN for the run's handle: the
        // flag says THAT it failed, this says why.  Taken by whoever
        // publishes the failure.
        ExecutionDomain& d = *domainForThisThread();
        std::lock_guard<std::mutex> lock(d.errorMutex);
        d.errorMessage = message;
    }
    if (!thread || thread->frames.empty()) {
        publishErrorAndWake();
        const std::string text = "error: " + message;
        OutputEventView event;
        event.kind = OutputKind::Diagnostic;
        event.severity = OutputSeverity::Error;
        event.channel = "stderr";
        event.category = "runtime";
        event.text = text;
        event.flush = true;
        emitOutput(event, OutputDelivery::LocalAndCallRoute);
        resetStack();
        return;
    }

    auto frame { thread->frames.end()-1 };

    size_t instruction = frame->ip -
        asFunction(asClosure(frame->closure)->function)->chunk->code.begin() - 1;
    auto chunk = asFunction(asClosure(frame->closure)->function)->chunk;
    int line = chunk->getLine(instruction);
    int col  = chunk->getColumn(instruction);
    std::string fname = toUTF8StdString(chunk->sourceName);

    std::ostringstream rendered;
    // Render stack metadata only.  Source-file lookup belongs to the terminal
    // sink so an asynchronous embedding can defer it off the driver thread.
    for(auto it = thread->frames.begin(); it != thread->frames.end(); ++it) {
        const CallFrame& f { *it };
        auto c = asFunction(asClosure(f.closure)->function)->chunk;
        size_t instr = 0;
        if (f.ip > c->code.begin())
            instr = f.ip - c->code.begin() - 1;
        int ln = c->getLine(instr);
        int cl = c->getColumn(instr);
        std::string fn = toUTF8StdString(c->sourceName);
        ustring funcName = asFunction(asClosure(f.closure)->function)->name;
        if (funcName.isEmpty())
            funcName = ustring("<script>");
        if (!fn.empty())
            rendered << fn << ':' << ln << ':' << cl << ": in "
                     << toUTF8StdString(funcName) << '\n';
        else
            rendered << "[line " << ln << ':' << cl << "]: in "
                     << toUTF8StdString(funcName) << '\n';
    }

    if (!fname.empty())
        rendered << fname << ':' << line << ':' << col << ": error: ";
    else
        rendered << "[line " << line << ':' << col << "]: error: ";
    rendered << message;

    const std::string text = rendered.str();

    // A thread driven in real-time slices cannot park here: its stop is
    // published without parking and the error's teardown waits for the
    // release, on the run's next slice (the frames stay inspectable).
    if (deferFatalForDebugger(text, chunk.get(), instruction)) {
        thread->deferredFatal = Thread::DeferredFatal{ true, text, fname, line, col };
        return;
    }

    // Debugger exception stop: with the policy armed, publish an Exception
    // stop and PARK -- before the error flag starts terminating other
    // threads and before resetStack() destroys this stack -- so the
    // failure is inspectable exactly where it happened.  On release
    // (continue/terminate), fall through to the pre-existing teardown,
    // which then runs exactly once.  Excluded, as at statement boundaries:
    // RT/GC-yield slices (deferred above) and bounded dataflow eval
    // sections, which must not park here.
    debugFatalStopIfArmed(text, chunk.get(), instruction);

    publishErrorAndWake();
    emitRuntimeErrorDiagnostic(text, fname, line, col);
    resetStack();
}

void VM::publishRuntimeErrorAndWake()
{
    setRuntimeErrorFlag();
    // Wake all threads so they can notice the error flag and terminate
    threads.apply([](const std::pair<const uint64_t, ptr<Thread>>& entry){
        if (entry.second)
            entry.second->wake();
    });
}

void VM::emitRuntimeErrorDiagnostic(const std::string& text, const std::string& fname, int line, int col)
{
    OutputEventView event;
    event.kind = OutputKind::Diagnostic;
    event.severity = OutputSeverity::Error;
    event.channel = "stderr";
    event.category = "runtime";
    event.text = text;
    event.flush = true;
    if (!fname.empty() && line > 0) {
        event.presentation = OutputPresentation::SourceExcerpt;
        event.source = OutputSourceLocationView{
            fname,
            static_cast<std::uint32_t>(line),
            static_cast<std::uint32_t>(std::max(0, col))
        };
    }
    emitOutput(event, OutputDelivery::LocalAndCallRoute);
}

bool VM::fatalDeferrable()
{
    auto& coord = stopCoordinator();
    return coord.stopOnFatal() && thread && thread->execute_depth == 1
        && thread->dataflowEvalDepth == 0
        && !thread->debugExcluded.load(std::memory_order_relaxed)
        && (SimpleMarkSweepGC::inGCYieldSectionOnThisThread() || thread->rtYieldOnGC)
        && coord.workerReady();
}

bool VM::deferFatalForDebugger(const std::string& description, Chunk* chunk, size_t instruction)
{
    // Only the OUTERMOST execution of a thread the host drives in slices: a
    // nested one (a native callback) must complete, and its invoker expects
    // the error now.
    if (!fatalDeferrable())
        return false;
    auto& coord = stopCoordinator();
    int32_t stmtIdx = -1;
    if (chunk && chunk->debugInfo)
        stmtIdx = debugLocateStatement(*chunk->debugInfo, uint32_t(instruction));
    // canNotify=false: the RT shape (the worker's poll picks it up).  If a
    // stop is already forming or in force, the error joins it.
    if (!coord.tryBeginAsyncStop(DebugStopReason::Exception, thread->id(),
                                 stmtIdx >= 0 ? static_cast<const void*>(chunk) : nullptr,
                                 stmtIdx >= 0 ? uint32_t(stmtIdx) : 0,
                                 /*canNotify=*/false, description)
        && !coord.stopFormingOrActive())
        return false;
    coord.ackNoPark(*thread);
    return true;
}



//
// builtins

void VM::defineBuiltinFunctions()
{
    for (auto& mod : builtinModules) {
        try {
           mod->registerBuiltins(*this);
        } catch (std::exception& e) {
            runtimeError("Error registering builtins for module '%s': %s",
                         toUTF8StdString(asModuleType(mod->moduleType())->name).c_str(), e.what());
            return;
        }
    }
}

void VM::defineBuiltinMethods()
{
    // Modules may pre-register builtin methods (e.g., sys.Time helpers) before
    // the VM installs its core methods. Guard against skipping this setup only
    // when the canonical "list.append" hook is already present.
    const auto appendHash = toUnicodeString("append").hashCode();
    auto listIt = builtinMethods.find(ValueType::List);
    if (listIt != builtinMethods.end() && listIt->second.find(appendHash) != listIt->second.end()) {
        return;
    }

    // noMutateSelf / noMutateArgs flags:
    //   noMutateSelf=true  → method reads but doesn't mutate receiver
    //   noMutateArgs bits  → bit N set means arg N is read-only (not mutated)
    // These flags enable the VM to skip snapshot isolation for const dispatch.

    // Vector methods — all read-only on self
    defineBuiltinMethod(ValueType::Vector, "norm", std::mem_fn(&VM::vector_norm_builtin),
                        false, nullptr, {}, Value::nilVal(), /*noMutateSelf=*/true);
    defineBuiltinMethod(ValueType::Vector, "sum", std::mem_fn(&VM::vector_sum_builtin),
                        false, nullptr, {}, Value::nilVal(), /*noMutateSelf=*/true);
    defineBuiltinMethod(ValueType::Vector, "min", std::mem_fn(&VM::vector_min_builtin),
                        false, nullptr, {}, Value::nilVal(), /*noMutateSelf=*/true);
    defineBuiltinMethod(ValueType::Vector, "max", std::mem_fn(&VM::vector_max_builtin),
                        false, nullptr, {}, Value::nilVal(), /*noMutateSelf=*/true);
    defineBuiltinMethod(ValueType::Vector, "normalized", std::mem_fn(&VM::vector_normalized_builtin),
                        false, nullptr, {}, Value::nilVal(), /*noMutateSelf=*/true);
    defineBuiltinMethod(ValueType::Vector, "dot", std::mem_fn(&VM::vector_dot_builtin),
                        false, nullptr, {}, Value::nilVal(), /*noMutateSelf=*/true, /*noMutateArgs=*/0x1);

    // Matrix methods — all read-only on self
    defineBuiltinMethod(ValueType::Matrix, "rows", std::mem_fn(&VM::matrix_rows_builtin),
                        false, nullptr, {}, Value::nilVal(), /*noMutateSelf=*/true);
    defineBuiltinMethod(ValueType::Matrix, "cols", std::mem_fn(&VM::matrix_cols_builtin),
                        false, nullptr, {}, Value::nilVal(), /*noMutateSelf=*/true);
    defineBuiltinMethod(ValueType::Matrix, "transpose", std::mem_fn(&VM::matrix_transpose_builtin),
                        false, nullptr, {}, Value::nilVal(), /*noMutateSelf=*/true);
    defineBuiltinMethod(ValueType::Matrix, "determinant", std::mem_fn(&VM::matrix_determinant_builtin),
                        false, nullptr, {}, Value::nilVal(), /*noMutateSelf=*/true);
    defineBuiltinMethod(ValueType::Matrix, "inverse", std::mem_fn(&VM::matrix_inverse_builtin),
                        false, nullptr, {}, Value::nilVal(), /*noMutateSelf=*/true);
    defineBuiltinMethod(ValueType::Matrix, "trace", std::mem_fn(&VM::matrix_trace_builtin),
                        false, nullptr, {}, Value::nilVal(), /*noMutateSelf=*/true);
    defineBuiltinMethod(ValueType::Matrix, "norm", std::mem_fn(&VM::matrix_norm_builtin),
                        false, nullptr, {}, Value::nilVal(), /*noMutateSelf=*/true);
    defineBuiltinMethod(ValueType::Matrix, "sum", std::mem_fn(&VM::matrix_sum_builtin),
                        false, nullptr, {}, Value::nilVal(), /*noMutateSelf=*/true);
    defineBuiltinMethod(ValueType::Matrix, "min", std::mem_fn(&VM::matrix_min_builtin),
                        false, nullptr, {}, Value::nilVal(), /*noMutateSelf=*/true);
    defineBuiltinMethod(ValueType::Matrix, "max", std::mem_fn(&VM::matrix_max_builtin),
                        false, nullptr, {}, Value::nilVal(), /*noMutateSelf=*/true);

    // Tensor methods — all read-only on self
    defineBuiltinMethod(ValueType::Tensor, "min", std::mem_fn(&VM::tensor_min_builtin),
                        false, nullptr, {}, Value::nilVal(), /*noMutateSelf=*/true);
    defineBuiltinMethod(ValueType::Tensor, "max", std::mem_fn(&VM::tensor_max_builtin),
                        false, nullptr, {}, Value::nilVal(), /*noMutateSelf=*/true);
    defineBuiltinMethod(ValueType::Tensor, "sum", std::mem_fn(&VM::tensor_sum_builtin),
                        false, nullptr, {}, Value::nilVal(), /*noMutateSelf=*/true);
    defineBuiltinMethod(ValueType::Tensor, "to_bytes", std::mem_fn(&VM::tensor_to_bytes_builtin),
                        false, nullptr, {}, Value::nilVal(), /*noMutateSelf=*/true);
    {
        // astype(dtype, scale=1.0) — registered with a func type so scale can
        // be passed by name (t.astype('float32', scale=0.001)).
        using PT = type::Type::FuncType::ParamType;
        ptr<type::Type> astypeType = make_ptr<type::Type>(type::BuiltinType::Func);
        astypeType->func = type::Type::FuncType();
        PT pDtype(toUnicodeString("dtype"));
        pDtype.type = make_ptr<type::Type>(type::BuiltinType::String);
        pDtype.hasDefault = false;
        PT pScale(toUnicodeString("scale"));
        pScale.type = make_ptr<type::Type>(type::BuiltinType::Real);
        pScale.hasDefault = true;
        astypeType->func->params = {pDtype, pScale};
        std::vector<Value> astypeDefaults{Value::nilVal(), Value::realVal(1.0)};
        defineBuiltinMethod(ValueType::Tensor, "astype", std::mem_fn(&VM::tensor_astype_builtin),
                            false, astypeType, astypeDefaults, Value::nilVal(), /*noMutateSelf=*/true);
    }
    defineBuiltinMethod(ValueType::Tensor, "shape", std::mem_fn(&VM::tensor_shape_builtin),
                        false, nullptr, {}, Value::nilVal(), /*noMutateSelf=*/true);
    defineBuiltinMethod(ValueType::Tensor, "dtype", std::mem_fn(&VM::tensor_dtype_builtin),
                        false, nullptr, {}, Value::nilVal(), /*noMutateSelf=*/true);
    defineBuiltinMethod(ValueType::Tensor, "dims", std::mem_fn(&VM::tensor_dims_builtin),
                        false, nullptr, {}, Value::nilVal(), /*noMutateSelf=*/true);
    defineBuiltinMethod(ValueType::Tensor, "take", std::mem_fn(&VM::tensor_take_builtin),
                        false, nullptr, {}, Value::nilVal(), /*noMutateSelf=*/true);
    defineBuiltinMethod(ValueType::Tensor, "reshape", std::mem_fn(&VM::tensor_reshape_builtin),
                        false, nullptr, {}, Value::nilVal(), /*noMutateSelf=*/true);
    defineBuiltinMethod(ValueType::Tensor, "fill", std::mem_fn(&VM::tensor_fill_builtin),
                        false, nullptr, {}, Value::nilVal());  // mutates self in place

    {
        // Fused gather-blit primitives (see tensor-fusion-design.md). Each
        // writes into self (the destination) and returns nil. Named params so
        // lut/mask/wrap can be passed by name. Indices/positions are the
        // leading positional args; lut/mask/wrap trail with defaults.
        using PT = type::Type::FuncType::ParamType;
        auto param = [](const char* name, type::BuiltinType bt, bool hasDefault) {
            PT p(toUnicodeString(name));
            p.type = make_ptr<type::Type>(bt);
            p.hasDefault = hasDefault;
            return p;
        };

        // sample_col(x, y0, y1, src, base, step, lut=nil, mask=nil, wrap=true)
        {
            ptr<type::Type> ft = make_ptr<type::Type>(type::BuiltinType::Func);
            ft->func = type::Type::FuncType();
            ft->func->params = {
                param("x", type::BuiltinType::Int, false),
                param("y0", type::BuiltinType::Int, false),
                param("y1", type::BuiltinType::Int, false),
                param("src", type::BuiltinType::Tensor, false),
                param("base", type::BuiltinType::Real, false),
                param("step", type::BuiltinType::Real, false),
                param("lut", type::BuiltinType::Tensor, true),
                param("mask", type::BuiltinType::Tensor, true),
                param("wrap", type::BuiltinType::Bool, true),
            };
            std::vector<Value> defs{Value::nilVal(), Value::nilVal(), Value::nilVal(),
                                    Value::nilVal(), Value::nilVal(), Value::nilVal(),
                                    Value::nilVal(), Value::nilVal(), Value(true)};
            defineBuiltinMethod(ValueType::Tensor, "sample_col",
                                std::mem_fn(&VM::tensor_sample_col_builtin),
                                false, ft, defs, Value::nilVal());  // mutates self
        }
        // sample_span(y, x0, x1, src, u0, du, v0, dv, lut=nil, wrap=true)
        {
            ptr<type::Type> ft = make_ptr<type::Type>(type::BuiltinType::Func);
            ft->func = type::Type::FuncType();
            ft->func->params = {
                param("y", type::BuiltinType::Int, false),
                param("x0", type::BuiltinType::Int, false),
                param("x1", type::BuiltinType::Int, false),
                param("src", type::BuiltinType::Tensor, false),
                param("u0", type::BuiltinType::Real, false),
                param("du", type::BuiltinType::Real, false),
                param("v0", type::BuiltinType::Real, false),
                param("dv", type::BuiltinType::Real, false),
                param("lut", type::BuiltinType::Tensor, true),
                param("wrap", type::BuiltinType::Bool, true),
            };
            std::vector<Value> defs{Value::nilVal(), Value::nilVal(), Value::nilVal(),
                                    Value::nilVal(), Value::nilVal(), Value::nilVal(),
                                    Value::nilVal(), Value::nilVal(), Value::nilVal(),
                                    Value(true)};
            defineBuiltinMethod(ValueType::Tensor, "sample_span",
                                std::mem_fn(&VM::tensor_sample_span_builtin),
                                false, ft, defs, Value::nilVal());  // mutates self
        }
        // remap(src, umap, vmap, lut=nil, wrap=false, clamp=true)
        {
            ptr<type::Type> ft = make_ptr<type::Type>(type::BuiltinType::Func);
            ft->func = type::Type::FuncType();
            ft->func->params = {
                param("src", type::BuiltinType::Tensor, false),
                param("umap", type::BuiltinType::Tensor, false),
                param("vmap", type::BuiltinType::Tensor, false),
                param("lut", type::BuiltinType::Tensor, true),
                param("wrap", type::BuiltinType::Bool, true),
                param("clamp", type::BuiltinType::Bool, true),
            };
            std::vector<Value> defs{Value::nilVal(), Value::nilVal(), Value::nilVal(),
                                    Value::nilVal(), Value(false), Value(true)};
            defineBuiltinMethod(ValueType::Tensor, "remap",
                                std::mem_fn(&VM::tensor_remap_builtin),
                                false, ft, defs, Value::nilVal());  // mutates self
        }
    }

    // Orient methods — all read-only on self
    defineBuiltinMethod(ValueType::Orient, "rotate", std::mem_fn(&VM::orient_rotate_builtin),
                        false, nullptr, {}, Value::nilVal(), /*noMutateSelf=*/true, /*noMutateArgs=*/0x1);
    defineBuiltinMethod(ValueType::Orient, "slerp", std::mem_fn(&VM::orient_slerp_builtin),
                        false, nullptr, {}, Value::nilVal(), /*noMutateSelf=*/true, /*noMutateArgs=*/0x3);
    defineBuiltinMethod(ValueType::Orient, "angle_to", std::mem_fn(&VM::orient_angle_to_builtin),
                        false, nullptr, {}, Value::nilVal(), /*noMutateSelf=*/true, /*noMutateArgs=*/0x1);
    defineBuiltinMethod(ValueType::Orient, "euler", std::mem_fn(&VM::orient_euler_builtin),
                        false, nullptr, {}, Value::nilVal(), /*noMutateSelf=*/true);

    // list.append/extend/insert/remove/pop mutate self; list.filter/map/reduce are registered from ModuleSys.
    defineBuiltinMethod(ValueType::List, "append", std::mem_fn(&VM::list_append_builtin),
                        false, nullptr, {}, Value::nilVal(), /*noMutateSelf=*/false, /*noMutateArgs=*/0x1);
    defineBuiltinMethod(ValueType::List, "extend", std::mem_fn(&VM::list_extend_builtin),
                        false, nullptr, {}, Value::nilVal(), /*noMutateSelf=*/false, /*noMutateArgs=*/0x1);
    defineBuiltinMethod(ValueType::List, "insert", std::mem_fn(&VM::list_insert_builtin),
                        false, nullptr, {}, Value::nilVal(), /*noMutateSelf=*/false, /*noMutateArgs=*/0x3);
    defineBuiltinMethod(ValueType::List, "remove", std::mem_fn(&VM::list_remove_builtin),
                        false, nullptr, {}, Value::nilVal(), /*noMutateSelf=*/false, /*noMutateArgs=*/0x1);
    defineBuiltinMethod(ValueType::List, "pop", std::mem_fn(&VM::list_pop_builtin),
                        false, nullptr, {}, Value::nilVal(), /*noMutateSelf=*/false, /*noMutateArgs=*/0x1);
    defineBuiltinMethod(ValueType::List, "reserve", std::mem_fn(&VM::list_reserve_builtin),
                        false, nullptr, {}, Value::nilVal(), /*noMutateSelf=*/false, /*noMutateArgs=*/0x1);
    defineBuiltinMethod(ValueType::List, "sampled", std::mem_fn(&VM::list_sampled_builtin),
                        false, nullptr, {}, Value::nilVal(), /*noMutateSelf=*/true);

    // String case-conversion methods — read-only on self (return new string)
    defineBuiltinMethod(ValueType::String, "upper", std::mem_fn(&VM::string_upper_builtin),
                        false, nullptr, {}, Value::nilVal(), /*noMutateSelf=*/true);
    defineBuiltinMethod(ValueType::String, "lower", std::mem_fn(&VM::string_lower_builtin),
                        false, nullptr, {}, Value::nilVal(), /*noMutateSelf=*/true);
    defineBuiltinMethod(ValueType::String, "capitalize", std::mem_fn(&VM::string_capitalize_builtin),
                        false, nullptr, {}, Value::nilVal(), /*noMutateSelf=*/true);
    defineBuiltinMethod(ValueType::String, "title", std::mem_fn(&VM::string_title_builtin),
                        false, nullptr, {}, Value::nilVal(), /*noMutateSelf=*/true);

#ifdef ROXAL_ENABLE_REGEX
    // String methods — all read-only on self and args
    defineBuiltinMethod(ValueType::String, "match", std::mem_fn(&VM::string_match_builtin),
                        false, nullptr, {}, Value::nilVal(), /*noMutateSelf=*/true, /*noMutateArgs=*/0x1);
    defineBuiltinMethod(ValueType::String, "search", std::mem_fn(&VM::string_search_builtin),
                        false, nullptr, {}, Value::nilVal(), /*noMutateSelf=*/true, /*noMutateArgs=*/0x1);
    defineBuiltinMethod(ValueType::String, "replace", std::mem_fn(&VM::string_replace_builtin),
                        false, nullptr, {}, Value::nilVal(), /*noMutateSelf=*/true, /*noMutateArgs=*/0x3);
    defineBuiltinMethod(ValueType::String, "split", std::mem_fn(&VM::string_split_builtin),
                        false, nullptr, {}, Value::nilVal(), /*noMutateSelf=*/true, /*noMutateArgs=*/0x1);
#else
    // Same names, same shapes, literal text instead of patterns -- see VM.h.
    defineBuiltinMethod(ValueType::String, "search", std::mem_fn(&VM::string_search_plain_builtin),
                        false, nullptr, {}, Value::nilVal(), /*noMutateSelf=*/true, /*noMutateArgs=*/0x1);
    defineBuiltinMethod(ValueType::String, "split", std::mem_fn(&VM::string_split_plain_builtin),
                        false, nullptr, {}, Value::nilVal(), /*noMutateSelf=*/true, /*noMutateArgs=*/0x1);
#endif

    // Signal methods — run/stop/tick/set mutate self; freq is read-only
    defineBuiltinMethod(ValueType::Signal, "run", std::mem_fn(&VM::signal_run_builtin));
    defineBuiltinMethod(ValueType::Signal, "stop", std::mem_fn(&VM::signal_stop_builtin));
    defineBuiltinMethod(ValueType::Signal, "tick", std::mem_fn(&VM::signal_tick_builtin));
    defineBuiltinMethod(ValueType::Signal, "freq", std::mem_fn(&VM::signal_freq_builtin),
                        false, nullptr, {}, Value::nilVal(), /*noMutateSelf=*/true);
    defineBuiltinMethod(ValueType::Signal, "domain", std::mem_fn(&VM::signal_domain_builtin));
    defineBuiltinMethod(ValueType::Signal, "set", std::mem_fn(&VM::signal_set_builtin),
                        false, nullptr, {}, Value::nilVal(), /*noMutateSelf=*/false, /*noMutateArgs=*/0x1);
    defineBuiltinMethod(ValueType::Signal, "on_changed", std::mem_fn(&VM::signal_on_changed_builtin), true);

    // Event methods — all mutate self (register/remove handlers)
    defineBuiltinMethod(ValueType::Event, "emit", std::mem_fn(&VM::event_emit_builtin), true,
                        nullptr, {}, Value::nilVal(), /*noMutateSelf=*/false, /*noMutateArgs=*/0x1);
    defineBuiltinMethod(ValueType::Object, "emit", std::mem_fn(&VM::event_emit_builtin), true,
                        nullptr, {}, Value::nilVal(), /*noMutateSelf=*/false, /*noMutateArgs=*/0x1);
    defineBuiltinMethod(ValueType::Event, "when", std::mem_fn(&VM::event_when_builtin), true);
    defineBuiltinMethod(ValueType::Event, "remove", std::mem_fn(&VM::event_remove_builtin), true);

    // NOTE: the dataflow engine is driven only by its own actor thread (the
    // run() call queued at VM construction) or by an embedding RT host via
    // tickFor().  There are deliberately NO script-facing actor methods for
    // driving it -- a script-side pump is a second concurrent scheduler.
    // Tests single-step via the sys global `_dataflow_tick()`, which hands
    // the tick to the engine thread and waits.
}

void VM::defineBuiltinMethod(ValueType type, const std::string& name, NativeFn fn,
                             bool isProc,
                             ptr<type::Type> funcType,
                             std::vector<Value> defaults,
                             Value declFunction,
                             bool noMutateSelf,
                             uint32_t noMutateArgs)
{
    auto us = toUnicodeString(name);
    BuiltinMethodInfo& info = builtinMethods[type][us.hashCode()];
    info = BuiltinMethodInfo(fn, isProc, funcType, std::move(defaults), declFunction,
                             0, noMutateSelf, noMutateArgs);
    info.name = name;
}

void VM::defineBuiltinProperties()
{
    if (!builtinProperties.empty())
        return;

    // Signal properties
    defineBuiltinProperty(ValueType::Signal, "value", &VM::signal_value_getter);
    defineBuiltinProperty(ValueType::Signal, "running", &VM::signal_running_getter);
    defineBuiltinProperty(ValueType::Signal, "name", &VM::signal_name_getter,
                         &VM::signal_name_setter);
    defineBuiltinProperty(ValueType::Signal, "on_input", &VM::signal_on_input_getter,
                         &VM::signal_on_input_setter);
    defineBuiltinProperty(ValueType::Object, "stackTrace", &VM::exception_stacktrace_getter);
    defineBuiltinProperty(ValueType::Object, "stackTraceString", &VM::exception_stacktrace_string_getter);
    defineBuiltinProperty(ValueType::Object, "detail", &VM::exception_detail_getter);

    // Range properties
    defineBuiltinProperty(ValueType::Range, "start", &VM::range_start_getter);
    defineBuiltinProperty(ValueType::Range, "stop", &VM::range_stop_getter);
    defineBuiltinProperty(ValueType::Range, "step", &VM::range_step_getter);
    defineBuiltinProperty(ValueType::Range, "closed", &VM::range_closed_getter);
    defineBuiltinProperty(ValueType::Range, "first", &VM::range_first_getter);
    defineBuiltinProperty(ValueType::Range, "last", &VM::range_last_getter);

    // Orient properties
    defineBuiltinProperty(ValueType::Orient, "rpy", &VM::orient_rpy_getter);
    defineBuiltinProperty(ValueType::Orient, "r", &VM::orient_r_getter);
    defineBuiltinProperty(ValueType::Orient, "p", &VM::orient_p_getter);
    defineBuiltinProperty(ValueType::Orient, "y", &VM::orient_y_getter);
    defineBuiltinProperty(ValueType::Orient, "quat", &VM::orient_quat_getter);
    defineBuiltinProperty(ValueType::Orient, "mat", &VM::orient_mat_getter);
    defineBuiltinProperty(ValueType::Orient, "axis", &VM::orient_axis_getter);
    defineBuiltinProperty(ValueType::Orient, "angle", &VM::orient_angle_getter);
    defineBuiltinProperty(ValueType::Orient, "inverse", &VM::orient_inverse_getter);
}

void VM::defineBuiltinProperty(ValueType type, const std::string& name, NativePropertyGetter getter, NativePropertySetter setter)
{
    auto us = toUnicodeString(name);
    BuiltinPropertyInfo& info = builtinProperties[type][us.hashCode()];
    info = BuiltinPropertyInfo(getter, setter);
    info.name = name;
}

Value VM::signal_value_getter(Value& receiver)
{
    #ifdef DEBUG_BUILD
    if (!isSignal(receiver))
        throw std::invalid_argument("signal.value property called on non-signal value");
    #endif

    ObjSignal* objSignal = asSignal(receiver);
    return objSignal->signal->lastValue();
}

Value VM::signal_running_getter(Value& receiver)
{
#ifdef DEBUG_BUILD
    if (!isSignal(receiver))
        throw std::invalid_argument("signal.running property called on non-signal value");
#endif

    return Value::boolVal(asSignal(receiver)->signal->isRunning());
}

// Run a builtin property's setter.  One that rejects the assignment throws:
// that becomes a catchable Roxal exception, and false is returned.  Raised
// AFTER the catch block, which only records the message -- see
// finishDeferredNativeCall for why (a wasm backend miscompile of handlers
// that run the unwinder).
bool VM::setBuiltinProperty(const BuiltinPropertyInfo& info, Value& receiver, const Value& value)
{
    bool rejected = false;
    std::string thrown;
    try {
        (this->*(info.setter))(receiver, value);
    } catch (std::exception& e) {
        rejected = true;
        thrown = e.what();
    }
    if (rejected)
        raiseException(Value::exceptionVal(Value::stringVal(toUnicodeString(thrown))));
    return !rejected;
}

// signal.on_input: what a change of inputs does to the function node this
// signal is an output of, while the node is forwarding a streaming call --
// 'finish' (the call runs to its end first; the default) or 'restart' (the
// call is cancelled).  See df::FuncNode::OnInput.  nil for a signal that is
// no node's output, which has no such policy; assigning one is an error.
Value VM::signal_on_input_getter(Value& receiver)
{
#ifdef DEBUG_BUILD
    if (!isSignal(receiver))
        throw std::invalid_argument("signal.on_input property called on non-signal value");
#endif

    auto producers = df::DataflowEngine::instance()->producersOfSignal(asSignal(receiver)->signal);
    if (producers.empty())
        return Value::nilVal();
    const bool restart = producers.front().first->onInput() == df::FuncNode::OnInput::Restart;
    return Value::stringVal(toUnicodeString(restart ? "restart" : "finish"));
}

void VM::signal_on_input_setter(Value& receiver, Value value)
{
#ifdef DEBUG_BUILD
    if (!isSignal(receiver))
        throw std::invalid_argument("signal.on_input property called on non-signal value");
#endif

    auto sig = asSignal(receiver)->signal;
    std::string policy;
    if (isString(value))
        policy = toUTF8StdString(asStringObj(value)->s);
    if (policy != "finish" && policy != "restart")
        throw std::invalid_argument("signal.on_input must be 'finish' or 'restart'");

    // A node's policy, set through any of its outputs.
    auto producers = df::DataflowEngine::instance()->producersOfSignal(sig);
    if (producers.empty())
        throw std::invalid_argument(
            "signal.on_input: signal '" + sig->name() + "' is not the output of a function node "
            "(set it on the signal a call such as `var out = f(sig)` gives)");
    for (auto& producer : producers)
        producer.first->setOnInput(policy == "restart" ? df::FuncNode::OnInput::Restart
                                                       : df::FuncNode::OnInput::Finish);
}

Value VM::signal_name_getter(Value& receiver)
{
#ifdef DEBUG_BUILD
    if (!isSignal(receiver))
        throw std::invalid_argument("signal.name property called on non-signal value");
#endif

    ObjSignal* objSignal = asSignal(receiver);
    return Value::stringVal(toUnicodeString(objSignal->signal->name()));
}

void VM::signal_name_setter(Value& receiver, Value value)
{
#ifdef DEBUG_BUILD
    if (!isSignal(receiver))
        throw std::invalid_argument("signal.name property called on non-signal value");
#endif

    ObjSignal* objSignal = asSignal(receiver);
    std::string newName;
    if (isString(value))
        newName = toUTF8StdString(asStringObj(value)->s);
    else
        newName = toString(value);

    objSignal->signal->rename(newName);
}

Value VM::exception_stacktrace_getter(Value& receiver)
{
#ifdef DEBUG_BUILD
    if (!isException(receiver))
        throw std::invalid_argument("exception.stackTrace property on non-exception");
#endif
    if (!isException(receiver)) {
        runtimeError("Undefined property 'stackTrace'");
        return Value::nilVal();
    }
    ObjException* ex = asException(receiver);
    return ex->stackTrace;
}

Value VM::exception_stacktrace_string_getter(Value& receiver)
{
#ifdef DEBUG_BUILD
    if (!isException(receiver))
        throw std::invalid_argument("exception.stackTraceString property on non-exception");
#endif
    if (!isException(receiver)) {
        runtimeError("Undefined property 'stackTraceString'");
        return Value::nilVal();
    }
    ObjException* ex = asException(receiver);
    std::string out = stackTraceToString(ex->stackTrace);
    return Value::stringVal(toUnicodeString(out));
}

Value VM::exception_detail_getter(Value& receiver)
{
#ifdef DEBUG_BUILD
    if (!isException(receiver))
        throw std::invalid_argument("exception.detail property on non-exception");
#endif
    if (!isException(receiver)) {
        runtimeError("Undefined property 'detail'");
        return Value::nilVal();
    }
    ObjException* ex = asException(receiver);
    return ex->detail;
}

Value VM::range_start_getter(Value& receiver)
{
    ObjRange* r = asRange(receiver);
    return r->start;
}

Value VM::range_stop_getter(Value& receiver)
{
    ObjRange* r = asRange(receiver);
    return r->stop;
}

Value VM::range_step_getter(Value& receiver)
{
    ObjRange* r = asRange(receiver);
    return r->step.isNil() ? Value::intVal(1) : r->step;
}

Value VM::range_closed_getter(Value& receiver)
{
    ObjRange* r = asRange(receiver);
    return Value::boolVal(r->closed);
}

Value VM::range_first_getter(Value& receiver)
{
    ObjRange* r = asRange(receiver);
    auto len = r->length();
    if (len == 0) return Value::nilVal();
    if (len > 0) return Value(r->targetIndex(0));
    // Indeterminate length: first is known if start is known
    if (!r->start.isNil()) return r->start;
    return Value::nilVal();
}

Value VM::range_last_getter(Value& receiver)
{
    ObjRange* r = asRange(receiver);
    auto len = r->length();
    if (len == 0) return Value::nilVal();
    if (len > 0) return Value(r->targetIndex(len - 1));
    // Indeterminate length: last is known if stop is known (adjusted for closed/open)
    if (!r->stop.isNil()) {
        if (r->closed)
            return r->stop;
        else if (r->stop.isInt())
            return Value::intVal(r->stop.asInt() - 1);
    }
    return Value::nilVal();
}

Value VM::captureStacktrace()
{
    Value framesList { Value::listVal() };

    for(auto it = thread->frames.begin(); it != thread->frames.end(); ++it) {
        const CallFrame& frame { *it };
        Value frameDict { Value::dictVal() };

        ustring funcName = asFunction(asClosure(frame.closure)->function)->name;
        if (funcName.isEmpty())
            funcName = ustring("<script>");

        asDict(frameDict)->store(Value::stringVal(ustring("function")),
                                 Value::stringVal(funcName));

        auto chunk = asFunction(asClosure(frame.closure)->function)->chunk;
        size_t instruction = 0;
        if (frame.ip > chunk->code.begin())
            instruction = frame.ip - chunk->code.begin() - 1;
        int line = chunk->getLine(instruction);
        int col  = chunk->getColumn(instruction);

        asDict(frameDict)->store(Value::stringVal(ustring("line")), Value::intVal(line));
        asDict(frameDict)->store(Value::stringVal(ustring("col")), Value::intVal(col));

        asDict(frameDict)->store(Value::stringVal(ustring("filename")),
                                 Value::stringVal(chunk->sourceName));

        asList(framesList)->append(frameDict);
    }

    return framesList;
}

bool VM::resolveValue(Value& value)
{
    value.resolve();
    return !hasRuntimeError();
}

FutureStatus VM::tryResolveValue(Value& value)
{
    auto status = value.tryResolveFuture();
    if (status == FutureStatus::Resolved)
        value.resolveSignal();
    return status;
}

Value VM::awaitFutureInVM(Value future)
{
    if (!isFuture(future))
        return future;                        // completed immediately

    Thread* t = VM::thread.get();
    if (!t) {
        // No dispatch context to suspend in (host-side call): block for real.
        return asFuture(future)->asValue();
    }

    // Fast path: already resolved (or failed -- tryResolveValue raised).
    auto status = tryResolveValue(future);
    if (status == FutureStatus::Error)
        return Value::nilVal();
    if (status == FutureStatus::Resolved)
        return future;                        // resolved in place

    // Suspend exactly as sys.wait(for=...) does: the dispatch loop resolves
    // pendingWaitFor and finalizeWaitSuspension() writes the value into this
    // call's result slot. Both native result-delivery sites honor the
    // suspension (callNativeFn and the deferred-defaults continuation path).
    t->pendingWaitFor = future;
    t->beginWaitSuspension(Thread::WaitSuspension::ResultMode::PendingWaitTarget);
    return Value::nilVal();
}

FutureStatus VM::tryAwaitFuture(Value& v)
{
    auto s = v.tryResolveFuture();
    if (s == FutureStatus::Pending) {
        thread->awaitedFuture = v;
        (thread->frames.end() - 1)->ip = thread->instructionStart;
    }
    return s;
}

FutureStatus VM::tryAwaitFutures(Value& a, Value& b)
{
    auto s = a.tryResolveFuture();
    if (s == FutureStatus::Resolved)
        s = b.tryResolveFuture();
    if (s == FutureStatus::Pending) {
        thread->awaitedFuture = isFuture(a) ? a : b;
        (thread->frames.end() - 1)->ip = thread->instructionStart;
    }
    return s;
}

FutureStatus VM::tryAwaitValue(Value& v)
{
    auto s = tryResolveValue(v);
    if (s == FutureStatus::Pending) {
        thread->awaitedFuture = v;
        (thread->frames.end() - 1)->ip = thread->instructionStart;
    }
    return s;
}

FutureStatus VM::tryAwaitValues(Value& a, Value& b)
{
    auto s = tryResolveValue(a);
    if (s == FutureStatus::Resolved)
        s = tryResolveValue(b);
    if (s == FutureStatus::Pending) {
        thread->awaitedFuture = isFuture(a) ? a : b;
        (thread->frames.end() - 1)->ip = thread->instructionStart;
    }
    return s;
}

Value VM::event_emit_builtin(ArgsView args)
{
    if (args.empty())
        throw std::invalid_argument("event.emit expects an event receiver");

    const Value& receiver = args[0];

    auto parseTime = [](const Value& candidate) {
        if (!candidate.isNumber())
            throw std::invalid_argument("event.emit time argument must be numeric microseconds");
        return TimePoint::microSecs(candidate.asInt());
    };

    TimePoint when = TimePoint::currentTime();
    Value eventType = Value::nilVal();
    Value instance = Value::nilVal();
    ObjEventType* ev = nullptr;

    if (isEventType(receiver)) {
        throw std::invalid_argument("event.emit expects an event instance; call the event type to create one");
    } else if (isEventInstance(receiver)) {
        if (args.size() > 2)
            throw std::invalid_argument("event.emit expects optional time argument in microseconds");

        ObjEventInstance* inst = asEventInstance(receiver);
        if (!inst->typeHandle.isAlive() || !isEventType(inst->typeHandle))
            return Value::nilVal();

        eventType = inst->typeHandle;
        ev = asEventType(eventType);

        if (args.size() == 2)
            when = parseTime(args[1]);

        if (ev->subscribers.empty())
            return Value::nilVal();

        instance = receiver;
    } else {
        throw std::invalid_argument("event.emit expects an event instance receiver");
    }

    if (!ev)
        ev = asEventType(eventType);

    // Event instances are implicitly const once emitted (spec: Event Implicit Const).
    // Freeze before dispatch so all handlers receive a const snapshot.
    instance = createFrozenSnapshot(instance);

    Value eventWeak = eventType.weakRef();
    scheduleEventHandlers(eventWeak, ev, instance, when);

    return Value::nilVal();
}

Value VM::event_when_builtin(ArgsView args)
{
    if (args.size() != 2 || !isEventType(args[0]) || !isClosure(args[1]))
        throw std::invalid_argument("event.when expects event and closure argument");

    Value eventVal = args[0];
    Value closureVal = args[1];

    Value key = eventVal.weakRef();
    thread->eventHandlers[key].push_back(Thread::HandlerRegistration{closureVal, std::nullopt});

    ObjEventType* ev = asEventType(eventVal);
    ObjClosure* closure = asClosure(closureVal);
    if (closure->function.isNonNil()) {
        ObjFunction* fn = asFunction(closure->function);
        if (fn->arity > 1)
            throw std::invalid_argument("event handler must accept at most one argument");
    }
    closure->handlerThread = thread;
    ev->subscribers.push_back(closureVal.weakRef());

    return Value::nilVal();
}

Value VM::event_remove_builtin(ArgsView args)
{
    if (args.size() != 2 || !(isEventType(args[0]) || isSignal(args[0])) || !isClosure(args[1]))
        throw std::invalid_argument("event.remove expects event/signal and closure argument");

    Value eventVal = args[0];
    Value closureVal = args[1];

    ObjEventType* ev = nullptr;
    if (isEventType(eventVal)) {
        ev = asEventType(eventVal);
    } else {
        ObjSignal* sigObj = asSignal(eventVal);
        ev = sigObj->ensureChangeEventType();
        eventVal = sigObj->changeEventType;
        thread->eventToSignal.erase(eventVal.weakRef());
    }

    Value key = eventVal.weakRef();
    auto it = thread->eventHandlers.find(key);
    if (it != thread->eventHandlers.end()) {
        auto& handlers = it->second;
        for(auto hit = handlers.begin(); hit != handlers.end(); ) {
            if (hit->closure.isAlive() && asClosure(hit->closure) == asClosure(closureVal))
                hit = handlers.erase(hit);
            else
                ++hit;
        }
        if (handlers.empty())
            thread->eventHandlers.erase(it);
    }

    {
        ObjClosure* target = asClosure(closureVal);
        ev->subscribers.erase_if([target](const Value& sub) {
            return sub.isAlive() && asClosure(sub) == target;
        });
    }

    return Value::nilVal();
}



Value VM::vector_norm_builtin(ArgsView args)
{
    if (args.size() != 1 || !isVector(args[0]))
        throw std::invalid_argument("vector.norm expects no arguments");

    ObjVector* vec = asVector(args[0]);
    double n = vec->vec().norm();
    return Value::realVal(n);
}

Value VM::vector_sum_builtin(ArgsView args)
{
    if (args.size() != 1 || !isVector(args[0]))
        throw std::invalid_argument("vector.sum expects no arguments");

    ObjVector* vec = asVector(args[0]);
    double s = vec->vec().sum();
    return Value::realVal(s);
}

Value VM::vector_normalized_builtin(ArgsView args)
{
    if (args.size() != 1 || !isVector(args[0]))
        throw std::invalid_argument("vector.normalized expects no arguments");

    ObjVector* vec = asVector(args[0]);
    Eigen::VectorXd nvec = vec->vec().normalized();
    return Value::vectorVal(nvec);
}

Value VM::vector_dot_builtin(ArgsView args)
{
    if (args.size() != 2 || !isVector(args[0]) || !isVector(args[1]))
        throw std::invalid_argument("vector.dot expects single vector argument");

    ObjVector* v1 = asVector(args[0]);
    ObjVector* v2 = asVector(args[1]);
    if (v1->length() != v2->length())
        throw std::invalid_argument("vector.dot requires vectors of same length");

    double d = v1->vec().dot(v2->vec());
    return Value::realVal(d);
}

Value VM::matrix_rows_builtin(ArgsView args)
{
    if (args.size() != 1 || !isMatrix(args[0]))
        throw std::invalid_argument("matrix.rows expects no arguments");

    ObjMatrix* mat = asMatrix(args[0]);
    return Value::intVal(mat->rows());
}

Value VM::matrix_cols_builtin(ArgsView args)
{
    if (args.size() != 1 || !isMatrix(args[0]))
        throw std::invalid_argument("matrix.cols expects no arguments");

    ObjMatrix* mat = asMatrix(args[0]);
    return Value::intVal(mat->cols());
}

Value VM::matrix_transpose_builtin(ArgsView args)
{
    if (args.size() != 1 || !isMatrix(args[0]))
        throw std::invalid_argument("matrix.transpose expects no arguments");

    ObjMatrix* mat = asMatrix(args[0]);
    Eigen::MatrixXd tr = mat->mat().transpose();
    return Value::matrixVal(tr);
}

Value VM::matrix_determinant_builtin(ArgsView args)
{
    if (args.size() != 1 || !isMatrix(args[0]))
        throw std::invalid_argument("matrix.determinant expects no arguments");

    ObjMatrix* mat = asMatrix(args[0]);
    if (mat->rows() != mat->cols())
        throw std::invalid_argument("matrix.determinant requires a square matrix");

    double det = mat->mat().determinant();
    return Value::realVal(det);
}

Value VM::matrix_inverse_builtin(ArgsView args)
{
    if (args.size() != 1 || !isMatrix(args[0]))
        throw std::invalid_argument("matrix.inverse expects no arguments");

    ObjMatrix* mat = asMatrix(args[0]);
    if (mat->rows() != mat->cols())
        throw std::invalid_argument("matrix.inverse requires a square matrix");

    Eigen::MatrixXd inv = mat->mat().inverse();
    return Value::matrixVal(inv);
}

Value VM::matrix_trace_builtin(ArgsView args)
{
    if (args.size() != 1 || !isMatrix(args[0]))
        throw std::invalid_argument("matrix.trace expects no arguments");

    ObjMatrix* mat = asMatrix(args[0]);
    double tr = mat->mat().trace();
    return Value::realVal(tr);
}

Value VM::matrix_norm_builtin(ArgsView args)
{
    if (args.size() != 1 || !isMatrix(args[0]))
        throw std::invalid_argument("matrix.norm expects no arguments");

    ObjMatrix* mat = asMatrix(args[0]);
    double n = mat->mat().norm();
    return Value::realVal(n);
}

Value VM::matrix_sum_builtin(ArgsView args)
{
    if (args.size() != 1 || !isMatrix(args[0]))
        throw std::invalid_argument("matrix.sum expects no arguments");

    ObjMatrix* mat = asMatrix(args[0]);
    double s = mat->mat().sum();
    return Value::realVal(s);
}

Value VM::vector_min_builtin(ArgsView args)
{
    if (args.size() != 1 || !isVector(args[0]))
        throw std::invalid_argument("vector.min expects no arguments");

    ObjVector* vec = asVector(args[0]);
    return Value::realVal(vec->vec().minCoeff());
}

Value VM::vector_max_builtin(ArgsView args)
{
    if (args.size() != 1 || !isVector(args[0]))
        throw std::invalid_argument("vector.max expects no arguments");

    ObjVector* vec = asVector(args[0]);
    return Value::realVal(vec->vec().maxCoeff());
}

Value VM::matrix_min_builtin(ArgsView args)
{
    if (args.size() != 1 || !isMatrix(args[0]))
        throw std::invalid_argument("matrix.min expects no arguments");

    ObjMatrix* mat = asMatrix(args[0]);
    return Value::realVal(mat->mat().minCoeff());
}

Value VM::matrix_max_builtin(ArgsView args)
{
    if (args.size() != 1 || !isMatrix(args[0]))
        throw std::invalid_argument("matrix.max expects no arguments");

    ObjMatrix* mat = asMatrix(args[0]);
    return Value::realVal(mat->mat().maxCoeff());
}

Value VM::tensor_min_builtin(ArgsView args)
{
    if (args.size() != 1 || !isTensor(args[0]))
        throw std::invalid_argument("tensor.min expects no arguments");

    ObjTensor* t = asTensor(args[0]);
    int64_t n = t->numel();
    if (n == 0) throw std::invalid_argument("tensor.min on empty tensor");
    double minVal = t->at(0);
    const bool fast = withTensorDType(t->dtype(), [&]<typename T>() {
        const T* a = static_cast<const T*>(t->rawData());
        for (int64_t i = 1; i < n; ++i)
            minVal = std::min(minVal, static_cast<double>(a[i]));
    });
    if (!fast)
        for (int64_t i = 1; i < n; ++i)
            minVal = std::min(minVal, t->at(i));
    return Value::realVal(minVal);
}

Value VM::tensor_max_builtin(ArgsView args)
{
    if (args.size() != 1 || !isTensor(args[0]))
        throw std::invalid_argument("tensor.max expects no arguments");

    ObjTensor* t = asTensor(args[0]);
    int64_t n = t->numel();
    if (n == 0) throw std::invalid_argument("tensor.max on empty tensor");
    double maxVal = t->at(0);
    const bool fast = withTensorDType(t->dtype(), [&]<typename T>() {
        const T* a = static_cast<const T*>(t->rawData());
        for (int64_t i = 1; i < n; ++i)
            maxVal = std::max(maxVal, static_cast<double>(a[i]));
    });
    if (!fast)
        for (int64_t i = 1; i < n; ++i)
            maxVal = std::max(maxVal, t->at(i));
    return Value::realVal(maxVal);
}

Value VM::tensor_sum_builtin(ArgsView args)
{
    if (args.size() != 1 || !isTensor(args[0]))
        throw std::invalid_argument("tensor.sum expects no arguments");

    ObjTensor* t = asTensor(args[0]);
    int64_t n = t->numel();
    double s = 0.0;
    const bool fast = withTensorDType(t->dtype(), [&]<typename T>() {
        const T* a = static_cast<const T*>(t->rawData());
        for (int64_t i = 0; i < n; ++i)
            s += static_cast<double>(a[i]);
    });
    if (!fast)
        for (int64_t i = 0; i < n; ++i)
            s += t->at(i);
    return Value::realVal(s);
}

Value VM::tensor_to_bytes_builtin(ArgsView args)
{
    // Copy the tensor's raw dtype-native buffer into a packed byte list.
    if (args.size() != 1 || !isTensor(args[0]))
        throw std::invalid_argument("tensor.to_bytes expects no arguments");
    ObjTensor* t = asTensor(args[0]);
    size_t n = static_cast<size_t>(t->numel()) * tensorDTypeSize(t->dtype());
    const uint8_t* p = static_cast<const uint8_t*>(t->rawData());  // ORT arm ensures CPU
    return Value::listVal(std::vector<uint8_t>(p, p + n));
}

Value VM::tensor_shape_builtin(ArgsView args)
{
    // shape(): dimension sizes as a list of ints, e.g. [2, 3, 4].
    if (args.size() != 1 || !isTensor(args[0]))
        throw std::invalid_argument("tensor.shape expects no arguments");
    ObjTensor* t = asTensor(args[0]);
    Value list = Value::objVal(newListObj());
    for (int64_t dim : t->shape())
        asList(list)->append(Value::intVal(dim));
    return list;
}

Value VM::tensor_dtype_builtin(ArgsView args)
{
    // dtype(): element type name, e.g. 'float32'.
    if (args.size() != 1 || !isTensor(args[0]))
        throw std::invalid_argument("tensor.dtype expects no arguments");
    return Value::stringVal(toUnicodeString(to_string(asTensor(args[0])->dtype())));
}

Value VM::tensor_dims_builtin(ArgsView args)
{
    // dims(): number of dimensions (rank), e.g. 3 for a [2,3,4] tensor.
    if (args.size() != 1 || !isTensor(args[0]))
        throw std::invalid_argument("tensor.dims expects no arguments");
    return Value::intVal(static_cast<int64_t>(asTensor(args[0])->shape().size()));
}

Value VM::tensor_take_builtin(ArgsView args)
{
    // take(indices): gather rows of self along axis 0. Self is a table of
    // shape [N, ...rest]; `indices` is an integer tensor of any shape; the
    // result has shape indices.shape ++ rest and self's dtype:
    //   out[k, ...] = self[indices[k], ...]
    // One call does palette/LUT mapping (palette [256,3], indices [H,W] →
    // image [H,W,3]), class-id → color maps, texture row lookups, etc.
    if (args.size() != 2 || !isTensor(args[0]))
        throw std::invalid_argument("tensor.take(indices) expects an indices tensor");
    if (!isTensor(args[1]))
        throw std::invalid_argument("tensor.take(indices): indices must be an integer tensor");

    ObjTensor* table = asTensor(args[0]);
    ObjTensor* idx = asTensor(args[1]);
    if (table->rank() < 1)
        throw std::invalid_argument("tensor.take: table tensor must have rank >= 1");
    switch (idx->dtype()) {
        case TensorDType::Int8: case TensorDType::Int16: case TensorDType::Int32:
        case TensorDType::Int64: case TensorDType::UInt8: case TensorDType::UInt16:
            break;
        default:
            throw std::invalid_argument("tensor.take: indices must have an integer dtype, got " +
                                        to_string(idx->dtype()));
    }

    const std::vector<int64_t>& tshape = table->shape();
    const int64_t nRows = tshape[0];
    int64_t rowElems = 1;
    for (size_t d = 1; d < tshape.size(); ++d)
        rowElems *= tshape[d];
    const size_t elemSize = tensorDTypeSize(table->dtype());
    const size_t rowBytes = static_cast<size_t>(rowElems) * elemSize;

    std::vector<int64_t> outShape = idx->shape();
    outShape.insert(outShape.end(), tshape.begin() + 1, tshape.end());

    // Validate every index BEFORE allocating the output: a live newObj
    // unique_ptr must not be destroyed by a throw (UnreleasedObj contract),
    // and it keeps the copy loop check-free. The dtype switch above guarantees
    // withTensorDType dispatches, so both passes run typed (no per-element at()).
    const int64_t n = idx->numel();
    withTensorDType(idx->dtype(), [&]<typename I>() {
        const I* iv = static_cast<const I*>(idx->rawData());
        for (int64_t k = 0; k < n; ++k) {
            const int64_t i = static_cast<int64_t>(iv[k]);
            if (i < 0 || i >= nRows)
                throw std::out_of_range("tensor.take: index " + std::to_string(i) +
                                        " out of range [0, " + std::to_string(nRows) + ")");
        }
    });

    auto out = newTensorObj(outShape, table->dtype());
    const uint8_t* src = static_cast<const uint8_t*>(table->rawData());
    uint8_t* dst = static_cast<uint8_t*>(out->rawDataMut());
    withTensorDType(idx->dtype(), [&]<typename I>() {
        const I* iv = static_cast<const I*>(idx->rawData());
        for (int64_t k = 0; k < n; ++k) {
            const size_t i = static_cast<size_t>(static_cast<int64_t>(iv[k]));
            std::memcpy(dst + static_cast<size_t>(k) * rowBytes, src + i * rowBytes, rowBytes);
        }
    });
    return Value::objVal(std::move(out));
}

Value VM::tensor_reshape_builtin(ArgsView args)
{
    // reshape(d0, d1, ...) or reshape([d0, d1, ...]): the same elements
    // seen under another shape, sharing the buffer -- adding or dropping a
    // batch axis for a model's input or output costs nothing.
    if (args.empty() || !isTensor(args[0]))
        throw std::invalid_argument("tensor.reshape expects dimensions");

    std::vector<int64_t> shape;
    if (args.size() == 2 && isList(args[1])) {
        ObjList* dims = asList(args[1]);
        for (int32_t i = 0; i < dims->length(); ++i) {
            const Value d = dims->getElement(static_cast<size_t>(i));
            if (!d.isNumber())
                throw std::invalid_argument("tensor.reshape: dimensions must be numbers");
            shape.push_back(d.asInt());
        }
    } else {
        for (size_t i = 1; i < args.size(); ++i) {
            if (!args[i].isNumber())
                throw std::invalid_argument("tensor.reshape: dimensions must be numbers");
            shape.push_back(args[i].asInt());
        }
    }
    if (shape.empty())
        throw std::invalid_argument("tensor.reshape expects at least one dimension");
    return asTensor(args[0])->reshape(shape);
}

Value VM::tensor_fill_builtin(ArgsView args)
{
    // fill(value): set every element of self to value, in place.
    if (args.size() != 2 || !isTensor(args[0]))
        throw std::invalid_argument("tensor.fill(value) expects a number");
    if (!args[1].isNumber())
        throw std::invalid_argument("tensor.fill(value) expects a number");
    ObjTensor* t = asTensor(args[0]);
    const double v = args[1].isInt() ? static_cast<double>(args[1].asInt()) : args[1].asReal();
    const int64_t n = t->numel();
    if (t->dtype() == TensorDType::UInt8) {
        const int64_t iv = static_cast<int64_t>(v);
        if (iv >= 0 && iv <= 255 && static_cast<double>(iv) == v) {
            std::memset(t->rawDataMut(), static_cast<int>(iv), static_cast<size_t>(n));
            return Value::nilVal();
        }
    }
    const bool fast = withTensorDType(t->dtype(), [&]<typename T>() {
        T* o = static_cast<T*>(t->rawDataMut());
        const T tv = static_cast<T>(v);
        for (int64_t i = 0; i < n; ++i)
            o[i] = tv;
    });
    if (!fast)
        for (int64_t i = 0; i < n; ++i)
            t->setAt(i, v);
    return Value::nilVal();
}

namespace {

// --- fused gather-blit support (tensor.sample_col / sample_span / remap) ---

inline bool blitIsIntDtype(TensorDType d) {
    switch (d) {
        case TensorDType::Int8: case TensorDType::Int16: case TensorDType::Int32:
        case TensorDType::Int64: case TensorDType::UInt8: case TensorDType::UInt16:
            return true;
        default: return false;
    }
}

inline int64_t blitFloorMod(int64_t a, int64_t n) {
    int64_t r = a % n;
    return (r < 0) ? r + n : r;
}

// A validated gather source: resolves one output cell's value bytes for a
// source position `p` (flat index over the indexed axes). Shared by the three
// blit primitives — they differ only in how `p` and the destination cell are
// computed.
struct BlitSrc {
    ObjTensor* src = nullptr;
    const uint8_t* srcRaw = nullptr;
    size_t srcRowBytes = 0;      // bytes per indexed source element (direct path)
    ObjTensor* lut = nullptr;    // null in the direct-color/indexed-no-lut path
    const uint8_t* lutRaw = nullptr;
    size_t lutRowBytes = 0;
    int64_t lutRows = 0;
    ObjTensor* mask = nullptr;   // null unless masked (sprite transparency)
    size_t valBytes = 0;         // bytes written per output cell (== dst cell)

    // value bytes for source position p, or null if masked-out
    inline const uint8_t* value(int64_t p) const {
        if (mask && static_cast<int64_t>(mask->at(p)) == 0)
            return nullptr;
        if (lut) {
            int64_t si = static_cast<int64_t>(src->at(p));
            if (si < 0) si = 0;
            else if (si >= lutRows) si = lutRows - 1;
            return lutRaw + static_cast<size_t>(si) * lutRowBytes;
        }
        return srcRaw + static_cast<size_t>(p) * srcRowBytes;
    }
};

// Validate a gather source against destination `dst` and populate `b`. dst is
// [H,W] (indexed/scalar) or [H,W,C] (direct color); srcIndexDims is how many
// leading src axes are gathered (1 = column, 2 = span/remap). The value dtype
// (lut if present, else src) must equal dst's; indices/masks must be integer.
// Throws on any mismatch, before the caller mutates dst. Returns dst channels.
int64_t buildBlitSrc(ObjTensor* dst, ObjTensor* src, const Value& lutV,
                     const Value& maskV, int64_t srcIndexDims, BlitSrc& b,
                     const char* who)
{
    const int64_t dstRank = dst->rank();
    if (dstRank != 2 && dstRank != 3)
        throw std::invalid_argument(std::string(who) + ": destination must be 2-D [H,W] or 3-D [H,W,C]");
    const int64_t dstChannels = (dstRank == 3) ? dst->shape()[2] : 1;
    const size_t elemSize = tensorDTypeSize(dst->dtype());

    if (src->rank() < srcIndexDims)
        throw std::invalid_argument(std::string(who) + ": source rank too low");

    b.src = src;
    b.srcRaw = static_cast<const uint8_t*>(src->rawData());
    int64_t srcValElems = 1;
    for (int64_t d = srcIndexDims; d < src->rank(); ++d)
        srcValElems *= src->shape()[d];
    b.srcRowBytes = static_cast<size_t>(srcValElems) * tensorDTypeSize(src->dtype());

    ObjTensor* lut = (!lutV.isNil() && isTensor(lutV)) ? asTensor(lutV) : nullptr;
    b.mask = (!maskV.isNil() && isTensor(maskV)) ? asTensor(maskV) : nullptr;

    if (lut) {
        // indexed: src holds integer indices into lut; lut supplies the values
        if (!blitIsIntDtype(src->dtype()))
            throw std::invalid_argument(std::string(who) + ": src must be an integer tensor when a lut is given");
        if (lut->rank() < 1 || lut->rank() > 2)
            throw std::invalid_argument(std::string(who) + ": lut must be 1-D [M] or 2-D [M,C]");
        if (lut->dtype() != dst->dtype())
            throw std::invalid_argument(std::string(who) + ": lut dtype must match destination");
        const int64_t lutChannels = (lut->rank() == 2) ? lut->shape()[1] : 1;
        if (lutChannels != dstChannels)
            throw std::invalid_argument(std::string(who) + ": lut channels must match destination channels");
        b.lut = lut;
        b.lutRaw = static_cast<const uint8_t*>(lut->rawData());
        b.lutRows = lut->shape()[0];
        b.lutRowBytes = static_cast<size_t>(lutChannels) * elemSize;
        b.valBytes = b.lutRowBytes;
    } else {
        // direct: src supplies the values (scalar indexed frame, or color rows)
        if (src->dtype() != dst->dtype())
            throw std::invalid_argument(std::string(who) + ": src dtype must match destination (or supply a lut)");
        if (srcValElems != dstChannels)
            throw std::invalid_argument(std::string(who) + ": src channels must match destination channels");
        b.valBytes = static_cast<size_t>(srcValElems) * elemSize;
    }

    if (b.mask && !blitIsIntDtype(b.mask->dtype()))
        throw std::invalid_argument(std::string(who) + ": mask must be an integer tensor");
    return dstChannels;
}

} // namespace

Value VM::tensor_sample_col_builtin(ArgsView args)
{
    // sample_col(x, y0, y1, src, base, step, lut=nil, mask=nil, wrap=true):
    // 1-D affine gather into destination column x, rows [y0,y1). For output
    // row k: idx = wrap? floormod(int(base+step*k), N) : clamp; the value is
    // lut[src[idx]] (indexed) or src[idx] (direct); mask[idx]==0 leaves the
    // cell. Writes in place, returns nil. See tensor-fusion-design.md.
    if (args.size() < 7 || !isTensor(args[0]))
        throw std::invalid_argument("tensor.sample_col expects (x, y0, y1, src, base, step, ...)");
    ObjTensor* dst = asTensor(args[0]);
    if (args[0].isConst())
        throw std::invalid_argument("tensor.sample_col: destination is const");
    if (!args[1].isInt() || !args[2].isInt() || !args[3].isInt())
        throw std::invalid_argument("tensor.sample_col: x, y0, y1 must be ints");
    if (!isTensor(args[4]))
        throw std::invalid_argument("tensor.sample_col: src must be a tensor");
    if (!args[5].isNumber() || !args[6].isNumber())
        throw std::invalid_argument("tensor.sample_col: base, step must be numbers");
    ObjTensor* src = asTensor(args[4]);
    const int64_t x  = args[1].asInt();
    int64_t y0 = args[2].asInt();
    int64_t y1 = args[3].asInt();
    const double base = args[5].isInt() ? double(args[5].asInt()) : args[5].asReal();
    const double step = args[6].isInt() ? double(args[6].asInt()) : args[6].asReal();
    const Value lutV  = (args.size() > 7) ? args[7] : Value::nilVal();
    const Value maskV = (args.size() > 8) ? args[8] : Value::nilVal();
    const bool wrap   = (args.size() > 9 && args[9].isBool()) ? args[9].asBool() : true;

    const int64_t H = dst->shape()[0];
    const int64_t W = dst->shape()[1];
    if (x < 0 || x >= W)
        throw std::invalid_argument("tensor.sample_col: x out of range");
    const int64_t N = src->shape()[0];
    if (N <= 0)
        throw std::invalid_argument("tensor.sample_col: empty src");
    if (y0 < 0) y0 = 0;
    if (y1 > H) y1 = H;
    if (y1 <= y0) return Value::nilVal();

    BlitSrc b;
    buildBlitSrc(dst, src, lutV, maskV, 1, b, "tensor.sample_col");

    uint8_t* dstRaw = static_cast<uint8_t*>(dst->rawDataMut());
    const int64_t rows = y1 - y0;
    for (int64_t k = 0; k < rows; ++k) {
        int64_t ii = static_cast<int64_t>(std::floor(base + step * double(k)));
        int64_t idx = wrap ? blitFloorMod(ii, N)
                           : (ii < 0 ? 0 : (ii >= N ? N - 1 : ii));
        const uint8_t* vp = b.value(idx);
        if (!vp) continue;
        uint8_t* cell = dstRaw + static_cast<size_t>((y0 + k) * W + x) * b.valBytes;
        std::memcpy(cell, vp, b.valBytes);
    }
    return Value::nilVal();
}

Value VM::tensor_sample_span_builtin(ArgsView args)
{
    // sample_span(y, x0, x1, src, u0, du, v0, dv, lut=nil, wrap=true): 2-D
    // affine gather into destination row y, columns [x0,x1). For output col k:
    // ui=wrap(int(u0+du*k),SW), vi=wrap(int(v0+dv*k),SH); value is
    // lut[src[vi,ui]] or src[vi,ui]. Writes in place, returns nil.
    if (args.size() < 9 || !isTensor(args[0]))
        throw std::invalid_argument("tensor.sample_span expects (y, x0, x1, src, u0, du, v0, dv, ...)");
    ObjTensor* dst = asTensor(args[0]);
    if (args[0].isConst())
        throw std::invalid_argument("tensor.sample_span: destination is const");
    if (!args[1].isInt() || !args[2].isInt() || !args[3].isInt())
        throw std::invalid_argument("tensor.sample_span: y, x0, x1 must be ints");
    if (!isTensor(args[4]))
        throw std::invalid_argument("tensor.sample_span: src must be a tensor");
    for (int i = 5; i <= 8; ++i)
        if (!args[i].isNumber())
            throw std::invalid_argument("tensor.sample_span: u0, du, v0, dv must be numbers");
    ObjTensor* src = asTensor(args[4]);
    const int64_t y  = args[1].asInt();
    int64_t x0 = args[2].asInt();
    int64_t x1 = args[3].asInt();
    auto num = [](const Value& v) { return v.isInt() ? double(v.asInt()) : v.asReal(); };
    const double u0 = num(args[5]), du = num(args[6]);
    const double v0 = num(args[7]), dv = num(args[8]);
    const Value lutV = (args.size() > 9) ? args[9] : Value::nilVal();
    const bool wrap  = (args.size() > 10 && args[10].isBool()) ? args[10].asBool() : true;

    const int64_t H = dst->shape()[0];
    const int64_t W = dst->shape()[1];
    if (y < 0 || y >= H)
        throw std::invalid_argument("tensor.sample_span: y out of range");
    if (src->rank() < 2)
        throw std::invalid_argument("tensor.sample_span: src must be 2-D [SH,SW] (+channels)");
    const int64_t SH = src->shape()[0];
    const int64_t SW = src->shape()[1];
    if (SH <= 0 || SW <= 0)
        throw std::invalid_argument("tensor.sample_span: empty src");
    if (x0 < 0) x0 = 0;
    if (x1 > W) x1 = W;
    if (x1 <= x0) return Value::nilVal();

    BlitSrc b;
    buildBlitSrc(dst, src, lutV, Value::nilVal(), 2, b, "tensor.sample_span");

    uint8_t* dstRaw = static_cast<uint8_t*>(dst->rawDataMut());
    const int64_t cols = x1 - x0;
    for (int64_t k = 0; k < cols; ++k) {
        int64_t uu = static_cast<int64_t>(std::floor(u0 + du * double(k)));
        int64_t vv = static_cast<int64_t>(std::floor(v0 + dv * double(k)));
        int64_t ui = wrap ? blitFloorMod(uu, SW) : (uu < 0 ? 0 : (uu >= SW ? SW - 1 : uu));
        int64_t vi = wrap ? blitFloorMod(vv, SH) : (vv < 0 ? 0 : (vv >= SH ? SH - 1 : vv));
        const uint8_t* vp = b.value(vi * SW + ui);
        if (!vp) continue;
        uint8_t* cell = dstRaw + static_cast<size_t>(y * W + (x0 + k)) * b.valBytes;
        std::memcpy(cell, vp, b.valBytes);
    }
    return Value::nilVal();
}

Value VM::tensor_remap_builtin(ArgsView args)
{
    // remap(src, umap, vmap, lut=nil, wrap=false, clamp=true): gather each
    // destination pixel (r,c) from src at (int(vmap[r,c]), int(umap[r,c])).
    // umap/vmap are [H,W] floats. Out-of-range: wrap, else clamp, else skip
    // (leaves the destination pixel). General image warp (undistortion,
    // rectification, rotozoom). Writes in place, returns nil.
    if (args.size() < 4 || !isTensor(args[0]))
        throw std::invalid_argument("tensor.remap expects (src, umap, vmap, ...)");
    ObjTensor* dst = asTensor(args[0]);
    if (args[0].isConst())
        throw std::invalid_argument("tensor.remap: destination is const");
    if (!isTensor(args[1]) || !isTensor(args[2]) || !isTensor(args[3]))
        throw std::invalid_argument("tensor.remap: src, umap, vmap must be tensors");
    ObjTensor* src  = asTensor(args[1]);
    ObjTensor* umap = asTensor(args[2]);
    ObjTensor* vmap = asTensor(args[3]);
    const Value lutV = (args.size() > 4) ? args[4] : Value::nilVal();
    const bool wrap  = (args.size() > 5 && args[5].isBool()) ? args[5].asBool() : false;
    const bool clampToEdge = (args.size() > 6 && args[6].isBool()) ? args[6].asBool() : true;

    const int64_t H = dst->shape()[0];
    const int64_t W = dst->shape()[1];
    if (umap->rank() < 2 || vmap->rank() < 2 ||
        umap->shape()[0] != H || umap->shape()[1] != W ||
        vmap->shape()[0] != H || vmap->shape()[1] != W)
        throw std::invalid_argument("tensor.remap: umap/vmap must be [H,W] matching the destination");
    if (src->rank() < 2)
        throw std::invalid_argument("tensor.remap: src must be 2-D [SH,SW] (+channels)");
    const int64_t SH = src->shape()[0];
    const int64_t SW = src->shape()[1];
    if (SH <= 0 || SW <= 0)
        throw std::invalid_argument("tensor.remap: empty src");

    BlitSrc b;
    buildBlitSrc(dst, src, lutV, Value::nilVal(), 2, b, "tensor.remap");

    uint8_t* dstRaw = static_cast<uint8_t*>(dst->rawDataMut());
    const int64_t np = H * W;
    for (int64_t p = 0; p < np; ++p) {
        int64_t ui = static_cast<int64_t>(std::floor(umap->at(p)));
        int64_t vi = static_cast<int64_t>(std::floor(vmap->at(p)));
        if (wrap) {
            ui = blitFloorMod(ui, SW);
            vi = blitFloorMod(vi, SH);
        } else if (clampToEdge) {
            ui = ui < 0 ? 0 : (ui >= SW ? SW - 1 : ui);
            vi = vi < 0 ? 0 : (vi >= SH ? SH - 1 : vi);
        } else if (ui < 0 || ui >= SW || vi < 0 || vi >= SH) {
            continue;  // out of bounds and no wrap/clamp: leave the pixel
        }
        const uint8_t* vp = b.value(vi * SW + ui);
        if (!vp) continue;
        std::memcpy(dstRaw + static_cast<size_t>(p) * b.valBytes, vp, b.valBytes);
    }
    return Value::nilVal();
}

Value VM::tensor_astype_builtin(ArgsView args)
{
    // astype(dtype, scale=1.0): elementwise-convert to a new tensor of the
    // given dtype, multiplying each element by scale on the way. One call
    // turns e.g. a uint16 millimetre depth image into float32 metres:
    //   depth_m = t.astype('float32', scale=0.001)
    if (args.size() < 2 || !isTensor(args[0]))
        throw std::invalid_argument("tensor.astype(dtype, scale=1.0) expects a dtype");
    if (!isString(args[1]))
        throw std::invalid_argument("tensor.astype dtype must be a string");
    ObjTensor* src = asTensor(args[0]);
    TensorDType dstDtype = tensorDTypeFromString(toUTF8StdString(asStringObj(args[1])->s));

    double scale = 1.0;
    if (args.size() > 2 && !args[2].isNil()) {
        if (!args[2].isNumber())
            throw std::invalid_argument("tensor.astype scale must be a number");
        scale = args[2].isInt() ? static_cast<double>(args[2].asInt()) : args[2].asReal();
    }

    auto out = newTensorObj(src->shape(), dstDtype);
    ObjTensor* dst = out.get();
    const int64_t n = src->numel();
    // Nested dtype dispatch (src x dst) → one tight typed convert loop; the
    // generic at()/setAt() loop remains for Float16/Bool on either side.
    bool fast = false;
    withTensorDType(src->dtype(), [&]<typename S>() {
        fast = withTensorDType(dstDtype, [&]<typename D>() {
            const S* a = static_cast<const S*>(src->rawData());
            D* o = static_cast<D*>(dst->rawDataMut());
            for (int64_t i = 0; i < n; ++i)
                o[i] = static_cast<D>(static_cast<double>(a[i]) * scale);
        });
    });
    if (!fast)
        for (int64_t i = 0; i < n; ++i)
            dst->setAt(i, src->at(i) * scale);
    return Value::objVal(std::move(out));
}

// Orient helpers for creating quantity(rad) return values

static Value makeAngleQuantity(double radians)
{
    // Get the quantity type from globals
    auto maybeType = VM::instance().loadGlobal(toUnicodeString("quantity"));
    if (!maybeType.has_value())
        throw std::runtime_error("sys.quantity type not available");
    Value inst = Value::objectInstanceVal(maybeType.value());
    asObjectInstance(inst)->setProperty("_v", Value::realVal(radians));
    auto dims = Value::listVal(std::vector<Value>{Value::intVal(0), Value::intVal(0), Value::intVal(0), Value::intVal(1)});
    asObjectInstance(inst)->setProperty("_d", dims);
    return inst;
}

static Eigen::Vector3d orientToRPY(const Eigen::Quaterniond& q)
{
    Eigen::Matrix3d m = q.toRotationMatrix();
    Eigen::Vector3d ea = m.canonicalEulerAngles(2, 1, 0); // [yaw, pitch, roll]
    return Eigen::Vector3d(ea[2], ea[1], ea[0]); // [roll, pitch, yaw]
}

// Orient property getters

Value VM::orient_rpy_getter(Value& receiver)
{
    auto rpy = orientToRPY(asOrient(receiver)->quat());
    // Return a list of 3 angle quantities
    return Value::listVal(std::vector<Value>{
        makeAngleQuantity(rpy[0]),
        makeAngleQuantity(rpy[1]),
        makeAngleQuantity(rpy[2])
    });
}

Value VM::orient_r_getter(Value& receiver)
{
    auto rpy = orientToRPY(asOrient(receiver)->quat());
    return makeAngleQuantity(rpy[0]);
}

Value VM::orient_p_getter(Value& receiver)
{
    auto rpy = orientToRPY(asOrient(receiver)->quat());
    return makeAngleQuantity(rpy[1]);
}

Value VM::orient_y_getter(Value& receiver)
{
    auto rpy = orientToRPY(asOrient(receiver)->quat());
    return makeAngleQuantity(rpy[2]);
}

Value VM::orient_quat_getter(Value& receiver)
{
    auto& q = asOrient(receiver)->quat();
    Eigen::VectorXd v(4);
    v[0] = q.x(); v[1] = q.y(); v[2] = q.z(); v[3] = q.w();
    return Value::vectorVal(v);
}

Value VM::orient_mat_getter(Value& receiver)
{
    Eigen::Matrix3d m3 = asOrient(receiver)->quat().toRotationMatrix();
    Eigen::MatrixXd m(3,3);
    m = m3;
    return Value::matrixVal(m);
}

Value VM::orient_axis_getter(Value& receiver)
{
    Eigen::AngleAxisd aa(asOrient(receiver)->quat());
    Eigen::Vector3d axis = aa.axis();
    // For identity (angle ~0), AngleAxis may return arbitrary axis
    if (aa.angle() < 1e-12)
        axis = Eigen::Vector3d::UnitZ();
    Eigen::VectorXd v(3);
    v[0] = axis[0]; v[1] = axis[1]; v[2] = axis[2];
    return Value::vectorVal(v);
}

Value VM::orient_angle_getter(Value& receiver)
{
    Eigen::AngleAxisd aa(asOrient(receiver)->quat());
    return makeAngleQuantity(aa.angle());
}

Value VM::orient_inverse_getter(Value& receiver)
{
    return Value::orientVal(asOrient(receiver)->quat().inverse());
}

// Orient methods

Value VM::orient_rotate_builtin(ArgsView args)
{
    if (args.size() != 2 || !isOrient(args[0]) || !isVector(args[1]))
        throw std::invalid_argument("orient.rotate expects a single 3D vector argument");
    auto* rv = asVector(args[1]);
    if (rv->length() != 3)
        throw std::invalid_argument("orient.rotate requires a 3D vector");
    Eigen::Vector3d v(rv->vec()[0], rv->vec()[1], rv->vec()[2]);
    Eigen::Vector3d rotated = asOrient(args[0])->quat() * v;
    Eigen::VectorXd result(3);
    result[0] = rotated[0]; result[1] = rotated[1]; result[2] = rotated[2];
    return Value::vectorVal(result);
}

Value VM::orient_slerp_builtin(ArgsView args)
{
    if (args.size() != 3 || !isOrient(args[0]) || !isOrient(args[1]) || !args[2].isNumber())
        throw std::invalid_argument("orient.slerp expects (other_orient, t) where t is 0..1");
    double t = args[2].isReal() ? args[2].asReal() : static_cast<double>(args[2].asInt());
    Eigen::Quaterniond result = asOrient(args[0])->quat().slerp(t, asOrient(args[1])->quat());
    return Value::orientVal(result);
}

Value VM::orient_angle_to_builtin(ArgsView args)
{
    if (args.size() != 2 || !isOrient(args[0]) || !isOrient(args[1]))
        throw std::invalid_argument("orient.angle_to expects a single orient argument");
    double dot = asOrient(args[0])->quat().dot(asOrient(args[1])->quat());
    double angle = 2.0 * std::acos(std::min(std::abs(dot), 1.0));
    return makeAngleQuantity(angle);
}

Value VM::orient_euler_builtin(ArgsView args)
{
    if (args.size() != 2 || !isOrient(args[0]) || !isString(args[1]))
        throw std::invalid_argument("orient.euler expects a string argument (e.g. \"ZXZ\")");
    auto axes = parseEulerAxes(toUTF8StdString(asStringObj(args[1])->s));
    Eigen::Matrix3d m = asOrient(args[0])->quat().toRotationMatrix();
    Eigen::Vector3d ea = m.canonicalEulerAngles(axes[0], axes[1], axes[2]);
    return Value::listVal(std::vector<Value>{
        makeAngleQuantity(ea[0]),
        makeAngleQuantity(ea[1]),
        makeAngleQuantity(ea[2])
    });
}


Value VM::list_append_builtin(ArgsView args)
{
    if (args.size() != 2 || !isList(args[0]))
        throw std::invalid_argument("list.append expects single argument");

    // TODO: Signal values should be resolved when passed as function arguments
    // Currently signals may not be resolved immediately, requiring workarounds like arithmetic (0 + signal)
    ObjList* list = asList(args[0]);
    list->append(args[1]);
    return Value::nilVal();
}

Value VM::list_sampled_builtin(ArgsView args)
{
    if (args.size() != 1 || !isList(args[0]))
        throw std::invalid_argument("list.sampled expects no arguments");

    // Sample a BUNDLE -- a list of signals, as a multi-output node returns --
    // at one instant.  Reading each wire separately can straddle a tick
    // boundary and give a set of values that never existed together, so the
    // whole list is taken in one go.  Non-signal elements pass through, which
    // makes this meaningful on a mixed list too.
    const ObjList* list = asList(args[0]);
    std::vector<Value> values;
    values.reserve(size_t(list->length()));
    for (int32_t i = 0; i < list->length(); i++) {
        Value element = list->getElement(i);
        if (isSignal(element))
            element = asSignal(element)->signal->lastValue();
        values.push_back(element);
    }
    return Value::listVal(values);
}

Value VM::list_extend_builtin(ArgsView args)
{
    if (args.size() != 2 || !isList(args[0]))
        throw std::invalid_argument("list.extend expects a single list argument");
    if (!isList(args[1]))
        throw std::invalid_argument("list.extend expects a list argument (got " + args[1].typeName()
                                    + "); use list.append(x) to add a single element");
    asList(args[0])->concatenate(asList(args[1]));
    return Value::nilVal();
}

Value VM::list_insert_builtin(ArgsView args)
{
    if (args.size() != 3 || !isList(args[0]))
        throw std::invalid_argument("list.insert expects an index and a value");
    if (!args[1].isInt())
        throw std::invalid_argument("list.insert index must be an integer");
    asList(args[0])->insertAt(args[1].asInt(), args[2]);
    return Value::nilVal();
}

Value VM::list_remove_builtin(ArgsView args)
{
    if (args.size() != 2 || !isList(args[0]))
        throw std::invalid_argument("list.remove expects a single value argument");
    if (!asList(args[0])->removeValue(args[1], false))
        throw std::invalid_argument("list.remove: value not found in list");
    return Value::nilVal();
}

Value VM::list_pop_builtin(ArgsView args)
{
    if (args.empty() || !isList(args[0]) || args.size() > 2)
        throw std::invalid_argument("list.pop expects an optional index argument");
    int64_t index = -1;  // default: last element
    if (args.size() == 2) {
        if (!args[1].isInt())
            throw std::invalid_argument("list.pop index must be an integer");
        index = args[1].asInt();
    }
    return asList(args[0])->removeAt(index);  // throws std::out_of_range if empty/out-of-range
}

Value VM::list_reserve_builtin(ArgsView args)
{
    if (args.size() != 2 || !isList(args[0]))
        throw std::invalid_argument("list.reserve expects a single integer capacity argument");
    if (!args[1].isInt() || args[1].asInt() < 0)
        throw std::invalid_argument("list.reserve capacity must be a non-negative integer");
    asList(args[0])->reserve(static_cast<size_t>(args[1].asInt()));
    return Value::nilVal();
}

Value VM::string_upper_builtin(ArgsView args)
{
    if (args.size() != 1 || !isString(args[0]))
        throw std::invalid_argument("upper expects a single string argument");
    ustring result(asStringObj(args[0])->s);
    result.toUpper();
    return Value::stringVal(result);
}

Value VM::string_lower_builtin(ArgsView args)
{
    if (args.size() != 1 || !isString(args[0]))
        throw std::invalid_argument("lower expects a single string argument");
    ustring result(asStringObj(args[0])->s);
    result.toLower();
    return Value::stringVal(result);
}

Value VM::string_capitalize_builtin(ArgsView args)
{
    if (args.size() != 1 || !isString(args[0]))
        throw std::invalid_argument("capitalize expects a single string argument");
    ustring result(asStringObj(args[0])->s);
    result.toLower();
    if (result.isEmpty())
        return Value::stringVal(result);
    // First code point may be a surrogate pair — split on code-point boundary.
    code_point firstCp = result.char32At(0);
    int32_t firstLen = utf16_code_unit_count(firstCp);
    ustring head(result, 0, firstLen);
    head.toUpper();
    ustring tail(result, firstLen);
    head.append(tail);
    return Value::stringVal(head);
}

Value VM::string_title_builtin(ArgsView args)
{
    if (args.size() != 1 || !isString(args[0]))
        throw std::invalid_argument("title expects a single string argument");
    ustring result(asStringObj(args[0])->s);
    // The backend uses root-locale word boundaries where it supports title casing.
    result.toTitle();
    return Value::stringVal(result);
}

#ifdef ROXAL_ENABLE_REGEX
Value VM::string_match_builtin(ArgsView args)
{
    if (args.size() != 2 || !isString(args[0]))
        throw std::invalid_argument("string.match expects regex pattern argument");

    std::string subject = toUTF8StdString(asStringObj(args[0])->s);

    // Get the regex wrapper - either from a Regex object or compile a string pattern
    RegexWrapper* wrapper = nullptr;
    bool ownsWrapper = false;

    if (isObjectInstance(args[1])) {
        ObjectInstance* inst = asObjectInstance(args[1]);
        Value fpVal = inst->getProperty("_this");
        if (!fpVal.isNil() && isForeignPtr(fpVal)) {
            wrapper = static_cast<RegexWrapper*>(asForeignPtr(fpVal)->ptr);
        }
    } else if (isString(args[1])) {
        std::string pattern = toUTF8StdString(asStringObj(args[1])->s);
        wrapper = ModuleRegex::compilePattern(pattern, "");
        ownsWrapper = true;
    }

    if (!wrapper)
        throw std::invalid_argument("string.match expects Regex object or pattern string");

    pcre2_match_data* matchData = pcre2_match_data_create_from_pattern(wrapper->code, nullptr);
    int rc = pcre2_match(
        wrapper->code,
        reinterpret_cast<PCRE2_SPTR>(subject.c_str()),
        subject.length(),
        0, 0, matchData, nullptr
    );

    if (rc < 0) {
        pcre2_match_data_free(matchData);
        if (ownsWrapper) delete wrapper;
        return Value::nilVal();
    }

    PCRE2_SIZE* ovector = pcre2_get_ovector_pointer(matchData);

    // Build result list with the match and groups
    Value resultVal = Value::listVal();
    ObjList* result = asList(resultVal);

    for (int i = 0; i < rc; i++) {
        PCRE2_SIZE start = ovector[2*i];
        PCRE2_SIZE end = ovector[2*i + 1];
        if (start == PCRE2_UNSET) {
            result->append(Value::nilVal());
        } else {
            std::string matchStr = subject.substr(start, end - start);
            result->append(Value::stringVal(toUnicodeString(matchStr)));
        }
    }

    pcre2_match_data_free(matchData);
    if (ownsWrapper) delete wrapper;
    return resultVal;
}

Value VM::string_search_builtin(ArgsView args)
{
    if (args.size() != 2 || !isString(args[0]))
        throw std::invalid_argument("string.search expects regex pattern argument");

    std::string subject = toUTF8StdString(asStringObj(args[0])->s);

    RegexWrapper* wrapper = nullptr;
    bool ownsWrapper = false;

    if (isObjectInstance(args[1])) {
        ObjectInstance* inst = asObjectInstance(args[1]);
        Value fpVal = inst->getProperty("_this");
        if (!fpVal.isNil() && isForeignPtr(fpVal)) {
            wrapper = static_cast<RegexWrapper*>(asForeignPtr(fpVal)->ptr);
        }
    } else if (isString(args[1])) {
        std::string pattern = toUTF8StdString(asStringObj(args[1])->s);
        wrapper = ModuleRegex::compilePattern(pattern, "");
        ownsWrapper = true;
    }

    if (!wrapper)
        throw std::invalid_argument("string.search expects Regex object or pattern string");

    pcre2_match_data* matchData = pcre2_match_data_create_from_pattern(wrapper->code, nullptr);
    int rc = pcre2_match(
        wrapper->code,
        reinterpret_cast<PCRE2_SPTR>(subject.c_str()),
        subject.length(),
        0, 0, matchData, nullptr
    );

    int64_t index = -1;
    if (rc >= 0) {
        PCRE2_SIZE* ovector = pcre2_get_ovector_pointer(matchData);
        // PCRE2 matches against the UTF-8 encoding, so ovector[0] is a BYTE
        // offset -- but every other string index in Roxal (len(), s[i],
        // indexOf) counts UTF-16 units, so returning the raw offset gave a
        // number that could not be used to index the string it came from:
        // "héllo wörld".search("wörld") was 7 where s[6] is the 'w'. Convert.
        index = toUnicodeString(subject.substr(0, ovector[0])).length();
    }

    pcre2_match_data_free(matchData);
    if (ownsWrapper) delete wrapper;
    return Value::intVal(index);
}

Value VM::string_replace_builtin(ArgsView args)
{
    if (args.size() != 3 || !isString(args[0]))
        throw std::invalid_argument("string.replace expects pattern and replacement arguments");

    std::string subject = toUTF8StdString(asStringObj(args[0])->s);

    RegexWrapper* wrapper = nullptr;
    bool ownsWrapper = false;

    if (isObjectInstance(args[1])) {
        ObjectInstance* inst = asObjectInstance(args[1]);
        Value fpVal = inst->getProperty("_this");
        if (!fpVal.isNil() && isForeignPtr(fpVal)) {
            wrapper = static_cast<RegexWrapper*>(asForeignPtr(fpVal)->ptr);
        }
    } else if (isString(args[1])) {
        std::string pattern = toUTF8StdString(asStringObj(args[1])->s);
        wrapper = ModuleRegex::compilePattern(pattern, "");
        ownsWrapper = true;
    }

    if (!wrapper)
        throw std::invalid_argument("string.replace expects Regex object or pattern string");

    if (!isString(args[2]))
        throw std::invalid_argument("string.replace expects replacement string");

    std::string replacement = toUTF8StdString(asStringObj(args[2])->s);

    // Use PCRE2 substitute for replacement
    uint32_t options = PCRE2_SUBSTITUTE_OVERFLOW_LENGTH;
    if (wrapper->global)
        options |= PCRE2_SUBSTITUTE_GLOBAL;

    PCRE2_SIZE outlen = subject.length() * 2 + replacement.length() + 1;
    std::vector<PCRE2_UCHAR> output(outlen);

    int rc = pcre2_substitute(
        wrapper->code,
        reinterpret_cast<PCRE2_SPTR>(subject.c_str()),
        subject.length(),
        0,  // start offset
        options,
        nullptr,  // match data
        nullptr,  // match context
        reinterpret_cast<PCRE2_SPTR>(replacement.c_str()),
        replacement.length(),
        output.data(),
        &outlen
    );

    if (rc == PCRE2_ERROR_NOMEMORY) {
        // Retry with larger buffer
        output.resize(outlen + 1);
        rc = pcre2_substitute(
            wrapper->code,
            reinterpret_cast<PCRE2_SPTR>(subject.c_str()),
            subject.length(),
            0, options, nullptr, nullptr,
            reinterpret_cast<PCRE2_SPTR>(replacement.c_str()),
            replacement.length(),
            output.data(),
            &outlen
        );
    }

    if (ownsWrapper) delete wrapper;

    if (rc < 0) {
        // On error, return original string
        return args[0];
    }

    std::string result(reinterpret_cast<char*>(output.data()), outlen);
    return Value::stringVal(toUnicodeString(result));
}

Value VM::string_split_builtin(ArgsView args)
{
    if (args.size() != 2 || !isString(args[0]))
        throw std::invalid_argument("string.split expects regex pattern argument");

    std::string subject = toUTF8StdString(asStringObj(args[0])->s);

    RegexWrapper* wrapper = nullptr;
    bool ownsWrapper = false;

    if (isObjectInstance(args[1])) {
        ObjectInstance* inst = asObjectInstance(args[1]);
        Value fpVal = inst->getProperty("_this");
        if (!fpVal.isNil() && isForeignPtr(fpVal)) {
            wrapper = static_cast<RegexWrapper*>(asForeignPtr(fpVal)->ptr);
        }
    } else if (isString(args[1])) {
        std::string pattern = toUTF8StdString(asStringObj(args[1])->s);
        wrapper = ModuleRegex::compilePattern(pattern, "");
        ownsWrapper = true;
    }

    if (!wrapper)
        throw std::invalid_argument("string.split expects Regex object or pattern string");

    Value resultVal = Value::listVal();
    ObjList* result = asList(resultVal);

    pcre2_match_data* matchData = pcre2_match_data_create_from_pattern(wrapper->code, nullptr);
    PCRE2_SIZE offset = 0;

    while (offset < subject.length()) {
        int rc = pcre2_match(
            wrapper->code,
            reinterpret_cast<PCRE2_SPTR>(subject.c_str()),
            subject.length(),
            offset, 0, matchData, nullptr
        );

        if (rc < 0) {
            // No more matches - add rest of string
            std::string rest = subject.substr(offset);
            result->append(Value::stringVal(toUnicodeString(rest)));
            break;
        }

        PCRE2_SIZE* ovector = pcre2_get_ovector_pointer(matchData);
        PCRE2_SIZE matchStart = ovector[0];
        PCRE2_SIZE matchEnd = ovector[1];

        // Add part before match
        std::string part = subject.substr(offset, matchStart - offset);
        result->append(Value::stringVal(toUnicodeString(part)));

        // Handle zero-length matches
        if (matchEnd == matchStart) {
            offset = matchEnd + 1;
        } else {
            offset = matchEnd;
        }
    }

    pcre2_match_data_free(matchData);
    if (ownsWrapper) delete wrapper;
    return resultVal;
}

#else  // !ROXAL_ENABLE_REGEX

// Literal-text search and split. These are not a reduced regex engine: the
// argument is text to be found, never a pattern, so "a.b".split(".") yields
// ["a", "b"] here where a regex build treats "." as "any character". Splitting
// on a comma and locating a substring are ordinary string operations and should
// not require linking PCRE2 -- the wasm build has regex off, and without these
// perfectly reasonable code fails there and nowhere else.
//
// Everything else about them matches the regex versions, deliberately: the same
// arity, the same -1 for "not found", and the same treatment of the tail (a
// separator at the very end does not produce a trailing empty element).

Value VM::string_search_plain_builtin(ArgsView args)
{
    if (args.size() != 2 || !isString(args[0]) || !isString(args[1]))
        throw std::invalid_argument("string.search expects a string to search for");

    // A character index, i.e. the same units as s[i] and len(s), so the result
    // can be used to index the string. (The regex build returns a UTF-8 byte
    // offset here, which differs for non-ASCII text.)
    return Value::intVal(asStringObj(args[0])->s.indexOf(asStringObj(args[1])->s));
}

Value VM::string_split_plain_builtin(ArgsView args)
{
    if (args.size() != 2 || !isString(args[0]) || !isString(args[1]))
        throw std::invalid_argument("string.split expects a separator string");

    const ustring& subject = asStringObj(args[0])->s;
    const ustring& sep = asStringObj(args[1])->s;
    if (sep.isEmpty())
        throw std::invalid_argument("string.split separator must not be empty");

    Value resultVal = Value::listVal();
    ObjList* result = asList(resultVal);

    int32_t offset = 0;
    while (offset < subject.length()) {
        const int32_t at = subject.indexOf(sep, offset);
        if (at < 0) {
            result->append(Value::stringVal(subject.tempSubString(offset)));
            break;
        }
        result->append(Value::stringVal(subject.tempSubString(offset, at - offset)));
        offset = at + sep.length();
    }
    return resultVal;
}

#endif // ROXAL_ENABLE_REGEX

Value VM::signal_run_builtin(ArgsView args)
{
    if (args.size() != 1 || !isSignal(args[0]))
        throw std::invalid_argument("signal.run expects no arguments");

    ObjSignal* objSignal = asSignal(args[0]);
    auto sig = objSignal->signal;
    if (!sig->isSourceSignal())
        throw std::runtime_error("signal.run not supported for non-source signal");
    // Starting or stopping a source changes what the engine schedules; a node
    // body is a function of its inputs (see refuseNetworkChangeInNodeBody).
    if (inDataflowBody_)
        throw std::runtime_error("cannot run signal '" + sig->name()
                                 + "' from inside a dataflow node body");

    sig->run();
    return Value::nilVal();
}

Value VM::signal_stop_builtin(ArgsView args)
{
    if (args.size() != 1 || !isSignal(args[0]))
        throw std::invalid_argument("signal.stop expects no arguments");

    ObjSignal* objSignal = asSignal(args[0]);
    auto sig = objSignal->signal;
    if (!sig->isSourceSignal())
        throw std::runtime_error("signal.stop not supported for non-source signal");
    // Starting or stopping a source changes what the engine schedules; a node
    // body is a function of its inputs (see refuseNetworkChangeInNodeBody).
    if (inDataflowBody_)
        throw std::runtime_error("cannot stop signal '" + sig->name()
                                 + "' from inside a dataflow node body");

    sig->stop();
    return Value::nilVal();
}

Value VM::signal_tick_builtin(ArgsView args)
{
    if (args.size() != 1 || !isSignal(args[0]))
        throw std::invalid_argument("signal.tick expects no arguments");

    ObjSignal* objSignal = asSignal(args[0]);
    auto sig = objSignal->signal;
    if (!sig->isSourceSignal())
        throw std::runtime_error("signal.tick only supported for source signals");

    sig->tickOnce();
    return Value::nilVal();
}

Value VM::signal_freq_builtin(ArgsView args)
{
    if (args.size() != 1 || !isSignal(args[0]))
        throw std::invalid_argument("signal.freq expects no arguments");

    ObjSignal* objSignal = asSignal(args[0]);
    auto sig = objSignal->signal;
    return Value::intVal(sig->frequency());
}

Value VM::signal_domain_builtin(ArgsView args)
{
    if ((args.size() != 1 && args.size() != 2) || !isSignal(args[0]))
        throw std::invalid_argument("signal.domain expects an optional \"rt\"/\"background\" argument");

    ObjSignal* objSignal = asSignal(args[0]);
    auto sig = objSignal->signal;

    if (args.size() == 1) {
        const char* d = (sig->domain() == df::Signal::Domain::Background)
                            ? "background" : "rt";
        return Value::stringVal(toUnicodeString(d));
    }

    std::string domainStr = toString(args[1]);
    df::Signal::Domain domain;
    if (domainStr == "background")
        domain = df::Signal::Domain::Background;
    else if (domainStr == "rt")
        domain = df::Signal::Domain::RT;
    else
        throw std::runtime_error("signal.domain must be \"rt\" or \"background\", got '"+domainStr+"'");

    // Registered signals change domain only via the engine (serialized with
    // network-cache rebuilds, which read domains concurrently).
    if (auto engine = df::DataflowEngine::instance(false))
        engine->setSignalDomain(sig, domain);
    else
        sig->setDomain(domain);

    return args[0];
}

Value VM::signal_set_builtin(ArgsView args)
{
    if (args.size() != 2 || !isSignal(args[0]))
        throw std::invalid_argument("signal.set expects single value argument");

    setSignalChecked(asSignal(args[0]), args[1]);
    return Value::nilVal();
}

Value VM::signal_on_changed_builtin(ArgsView args)
{
    if (args.size() != 2 || !isSignal(args[0]) || !isClosure(args[1]))
        throw std::invalid_argument("signal.on_changed expects signal and closure argument");

    // As for a 'when' statement (OpCode::EventOn)
    if (inDataflowBody_)
        throw std::runtime_error("cannot register a change handler from inside a dataflow node body");

    Value signalVal = args[0];
    Value closureVal = args[1];

    ObjSignal* sigObj = asSignal(signalVal);
    ObjEventType* ev = sigObj->ensureChangeEventType();  // Lazy create SignalChanged event type
    Value eventVal = sigObj->changeEventType;

    // Register handler on current thread
    Value key = eventVal.weakRef();
    thread->eventHandlers[key].push_back(Thread::HandlerRegistration{closureVal, std::nullopt});

    // Validate closure arity (0 or 1 arguments allowed)
    ObjClosure* closure = asClosure(closureVal);
    if (closure->function.isNonNil()) {
        ObjFunction* fn = asFunction(closure->function);
        if (fn->arity > 1)
            throw std::invalid_argument("signal change handler must accept 0 or 1 arguments");
    }

    // Subscribe closure to event
    closure->handlerThread = thread;
    ev->subscribers.push_back(closureVal.weakRef());

    // Track the signal for this event
        thread->eventToSignal[eventVal.weakRef()] = signalVal.weakRef();

    return Value::nilVal();
}


//
// native

void VM::defineNativeFunctions()
{
    // native sys functions are now registered via ModuleSys
}


Value VM::dataflow_run_native(ArgsView args)
{
    // An exception out of run() ends the engine's periodic driver for the rest
    // of the process: the tick number stops advancing and every periodic signal
    // silently stops, while the VM, the host loop and event-driven islands all
    // carry on -- so the program looks alive and merely stops producing values.
    // Whatever handling the caller applies, report it first through the host
    // sink (direct worker-thread stderr is proxied and lost on wasm).
    try {
        df::DataflowEngine::instance()->run();
    } catch (const std::exception& e) {
        emitDiagnostic(std::string("dataflow engine stopped: ") + e.what(),
                       OutputSeverity::Error, "dataflow");
        throw;
    } catch (...) {
        emitDiagnostic("dataflow engine stopped: unknown exception",
                       OutputSeverity::Error, "dataflow");
        throw;
    }
    return Value::nilVal();
}

#ifdef ROXAL_ENABLE_FFI
Value VM::loadlib_native(ArgsView args)
{
    return roxal::loadlib_native(args);
}


Value VM::ffi_native(ArgsView args)
{
    return roxal::ffi_native(args);
}
#endif // ROXAL_ENABLE_FFI



ptr<BuiltinModule> VM::getBuiltinModule(const ustring& name)
{
    // Check eagerly-loaded modules first (e.g., sys)
    for (auto& m : builtinModules) {
        Value mt = m->moduleType();
        if (mt.isNil() || !isModuleType(mt))
            continue; // helper-only modules (e.g., grpc) do not expose a module type
        if (asModuleType(mt)->name == name)
            return m;
    }

    // Check lazy registry and trigger loading if registered
    return lazyModuleRegistry.ensureLoaded(name, *this);
}

std::vector<std::pair<ustring, Value>> VM::loadedBuiltinModuleTypes()
{
    std::vector<std::pair<ustring, Value>> types;
    for (const auto& module : builtinModules) {
        Value moduleType = module ? module->moduleType() : Value::nilVal();
        if (isModuleType(moduleType))
            types.emplace_back(asModuleType(moduleType)->name, moduleType);
    }
    for (const auto& [name, module] : lazyModuleRegistry.loadedModules()) {
        Value moduleType = module ? module->moduleType() : Value::nilVal();
        if (isModuleType(moduleType))
            types.emplace_back(toUnicodeString(name), moduleType);
    }
    return types;
}

Value VM::getBuiltinModuleType(const ustring& name)
{
    // Check eagerly-loaded modules first
    for (auto& m : builtinModules) {
        Value mt = m->moduleType();
        if (mt.isNil() || !isModuleType(mt))
            continue;
        if (asModuleType(mt)->name == name)
            return mt;
    }

    // Check lazy registry and trigger loading if registered
    if (lazyModuleRegistry.isRegistered(name)) {
        auto mod = lazyModuleRegistry.ensureLoaded(name, *this);
        if (mod)
            return mod->moduleType();
    }

    return Value::nilVal();
}

bool VM::executeBuiltinModuleScript(const std::string& path, Value moduleType)
{
    // Cover compile + module-script invoke (see ScopedGCMutatorCover); runs
    // on host threads outside execute() (VM construction, robot bootstrap).
    ScopedGCMutatorCover gcCover;

    debug_assert_msg(isModuleType(moduleType),"is ObjModuleType");
    std::filesystem::path openedPath;
    std::ifstream in;

    std::vector<std::string> searchRoots = modulePaths;
    for (const auto& candidate : VM::defaultModuleSearchPaths()) {
        if (std::find(searchRoots.begin(), searchRoots.end(), candidate) == searchRoots.end())
            searchRoots.push_back(candidate);
    }

    std::filesystem::path requested(path);
    std::vector<std::filesystem::path> candidates;
    auto addCandidate = [&](const std::filesystem::path& candidate) {
        if (candidate.empty())
            return;
        if (std::find(candidates.begin(), candidates.end(), candidate) != candidates.end())
            return;
        candidates.push_back(candidate);
    };

    // The search path before the working directory: a bare "sys.rox" must
    // never pick up whatever file of that name sits where the process
    // happened to start.
    if (requested.is_absolute()) {
        addCandidate(requested);
    } else {
        for (const auto& root : searchRoots)
            addCandidate(std::filesystem::path(root) / requested);
        addCandidate(requested);
    }

    for (const auto& candidate : candidates) {
        std::ifstream candidateStream(candidate);
        if (candidateStream.is_open()) {
            in = std::move(candidateStream);
            openedPath = candidate;
            break;
        }
    }

    if (!in.is_open()) {
        std::ostringstream oss;
        oss << "Cannot open builtin module script '" << path << "'";
        if (!candidates.empty()) {
            oss << " (searched:";
            bool first = true;
            for (const auto& candidate : candidates) {
                oss << (first ? " " : ", ") << candidate.string();
                first = false;
            }
            oss << ")";
        }
        runtimeError(oss.str());
        return false;
    }

    std::filesystem::path cacheSourcePath;
    try {
        cacheSourcePath = std::filesystem::canonical(std::filesystem::absolute(openedPath));
    } catch (...) {
        cacheSourcePath.clear();
    }

    RoxalCompiler compiler;
    compiler.setOutputBytecodeDisassembly(false);
    compiler.setCacheReadEnabled(cacheReadsEnabled());
    compiler.setCacheWriteEnabled(cacheWritesEnabled());
    compiler.setModulePaths(modulePaths);
    compiler.setModuleResolverVM(this);

    Value fn { Value::nilVal() };
    bool loadedFromCache = false;
    if (!cacheSourcePath.empty()) {
        Value cached = compiler.loadFileCache(cacheSourcePath, moduleType);
        if (cached.isNonNil()) {
            fn = cached;
            loadedFromCache = true;
        }
    }

    if (!loadedFromCache) {
        fn = compiler.compile(in, openedPath.string(), moduleType);
        if (!fn.isNil() && !cacheSourcePath.empty())
            compiler.storeFileCache(cacheSourcePath, fn);
    }

    if (fn.isNil())
        return false;   // the compiler has reported why

    Value closure { Value::closureVal(fn) };
    ptr<Thread> t = Thread::create(defaultDomain_, ThreadKind::Init);
    // Register the module-script Thread in the threads registry for the
    // duration of the run: the GC root scan discovers threads through the
    // registry (plus replThread/dataflowEngineThread and the COLLECTOR's own
    // VM::thread) -- an unregistered Thread's interpreter stack is invisible
    // to a collection performed by ANOTHER thread (e.g. the dataflow actor
    // participant), which would sweep objects this script still has live on
    // its stack.
    threads.store(t->id(), t);
    thread = t;
    resetStack();
    const ExecutionStatus status = invokeClosure(asClosure(closure), {}).first;
    thread = nullptr;
    threads.erase(t->id());
    return status == ExecutionStatus::OK;
}

void VM::registerBuiltinModule(ptr<BuiltinModule> module)
{
    // Note: Module-specific pointer registration (grpcModule, ddsModule) is now
    // handled by onModuleLoaded() hooks, called during lazy loading
    builtinModules.push_back(module);
    if (module) {
        if (isModuleType(module->moduleType()))
            asModuleType(module->moduleType())->kind = ModuleKind::Builtin;
        appendModulePaths(module->additionalModulePaths());
    }
}

std::optional<Value> VM::lookupUserModule(const ustring& qualifiedName)
{
    std::lock_guard<std::mutex> guard(userModuleRegistryMutex);
    auto it = userModuleRegistry.find(qualifiedName);
    if (it == userModuleRegistry.end())
        return std::nullopt;
    return it->second;
}

void VM::registerUserModule(const ustring& qualifiedName, const Value& moduleType)
{
    std::lock_guard<std::mutex> guard(userModuleRegistryMutex);
    // Insert-only; never overwrite.  Compilations are serialized by
    // preparationMutex_, so two of them cannot race past the pre-compile
    // lookup; a second registration of the same name can only come from a
    // re-import within ONE compilation, and the first wins.  (The compiler
    // does NOT re-read the canonical value after registering -- it keeps
    // compiling into the module it pre-allocated -- so serialization is what
    // makes this correct, not this map.)
    userModuleRegistry.emplace(qualifiedName, moduleType);
}

VM::ForgetModulesResult VM::forgetUserModules(
    const std::function<bool(const UserModuleInfo&)>& select)
{
    // No compilation may link against the registry while it changes.
    std::lock_guard<std::mutex> preparation(preparationMutex_);

    // Entries leave the registry only here (under the preparation lock) and
    // at shutdown, so its modules outlive this call: plain pointers will do,
    // with no Values held on a host thread's stack.
    std::vector<std::pair<ustring, ObjModuleType*>> registered;
    {
        std::lock_guard<std::mutex> guard(userModuleRegistryMutex);
        registered.reserve(userModuleRegistry.size());
        for (const auto& [name, module] : userModuleRegistry) {
            if (isModuleType(module))
                registered.emplace_back(name, asModuleType(module));
        }
    }

    std::unordered_map<std::string, SourceStamp> stamps;   // one stat per file
    auto currentStamp = [&](const std::string& path) -> const SourceStamp& {
        auto it = stamps.find(path);
        if (it == stamps.end())
            it = stamps.emplace(path, SourceStamp::of(path)).first;
        return it->second;
    };
    // The test a .roc load applies to its header (see
    // RoxalCompiler::loadModuleFromCache): every source the module was
    // compiled against must still be exactly what it was.
    auto isStale = [&](const ObjModuleType& module) {
        if (module.kind == ModuleKind::Package)
            return false;   // a namespace node has no source of its own
        const std::string own = toUTF8StdString(module.sourcePath);
        if (!own.empty() && module.linkInfo.stamp.isSet()
            && currentStamp(own) != module.linkInfo.stamp)
            return true;
        for (const auto& dep : module.linkInfo.deps) {
            if (dep.kind == ModuleKind::Builtin)
                continue;
            if (dep.kind == ModuleKind::Package) {
                // A namespace folder: stale once it gains an init.rox.
                std::error_code ec;
                if (std::filesystem::exists(dep.resolvedPath, ec))
                    return true;
                continue;
            }
            if (currentStamp(dep.resolvedPath) != dep.stamp)
                return true;
        }
        return false;
    };

    std::unordered_set<ustring> selected;
    for (const auto& [name, module] : registered) {
        UserModuleInfo info;
        info.name = toUTF8StdString(name);
        if (module->kind != ModuleKind::Package)
            info.sourcePath = toUTF8StdString(module->sourcePath);
        info.kind = module->kind;
        info.stale = isStale(*module);
        if (select(info))
            selected.insert(name);
    }

    ForgetModulesResult result;
    if (selected.empty())
        return result;

    // An importer left behind would keep the revision it linked while new
    // imports got the new one.  Its dependency list includes what it reached
    // transitively, so one pass finds importers at any depth.
    for (const auto& [name, module] : registered) {
        if (selected.count(name))
            continue;
        for (const auto& dep : module->linkInfo.deps) {
            if (dep.kind != ModuleKind::Builtin && selected.count(dep.qualifiedName)) {
                result.blockedBy.push_back(toUTF8StdString(name));
                break;
            }
        }
    }
    if (!result.blockedBy.empty()) {
        std::sort(result.blockedBy.begin(), result.blockedBy.end());
        return result;
    }

    {
        std::lock_guard<std::mutex> guard(userModuleRegistryMutex);
        for (const auto& name : selected) {
            userModuleRegistry.erase(name);
            result.forgotten.push_back(toUTF8StdString(name));
        }
    }
    std::sort(result.forgotten.begin(), result.forgotten.end());

    // The session compiler keeps its own map of what it has imported, which
    // would otherwise short-circuit the registry on the next fragment.  The
    // entries not forgotten are found again through the registry.
    if (replSession_ && replSession_->compiler)
        replSession_->compiler->clearImportedModules();
    return result;
}

void VM::clearUserModuleRegistry()
{
    // Everything is selected, so nothing can block.
    forgetUserModules([](const UserModuleInfo&) { return true; });
}

#ifdef ROXAL_ENABLE_GRPC
Value VM::importProtoModule(const std::string& path)
{
    if (!grpcModule)
        lazyModuleRegistry.ensureLoaded(toUnicodeString("grpc"), *this);
    if (!grpcModule)
        throw std::runtime_error("gRPC module not initialized");
    return grpcModule->importProto(path);
}
#endif
#ifdef ROXAL_ENABLE_DDS
Value VM::importIdlModule(const std::string& path,
                          const std::vector<std::string>& annotations,
                          std::vector<std::string>* outGlobals)
{
    if (!ddsModule)
        lazyModuleRegistry.ensureLoaded(toUnicodeString("dds"), *this);
    if (!ddsModule)
        throw std::runtime_error("DDS module not initialized");
    return ddsModule->importIdl(path, annotations, outGlobals);
}
#endif

void VM::dumpStackTraces()
{
    fprintf(stderr, "\n=== Stack traces ===\n");
    threads.apply([this](const std::pair<const uint64_t, ptr<Thread>>& entry){
        if (!entry.second)
            return;

        ptr<Thread> t = entry.second;

        fprintf(stderr, "-- Thread %llu --\n", (unsigned long long)entry.first);

        if (t->frames.empty()) {
            fprintf(stderr, "<no frames>\n");
            return;
        }

        auto current = thread;
        thread = t;
        Value framesVal = captureStacktrace();
        thread = current;

        std::string traceStr = stackTraceToString(framesVal);
        fprintf(stderr, "%s", traceStr.c_str());
    });
    fflush(stderr);
}

ExecutionStatus VM::joinDomainThreads(uint64_t domainId)
{
    // Same as joinAllThreads(): joining the domain is the end of its
    // execution, so refuse new stops and release any active one.
    if (stopCoordinator_)
        stopCoordinator_->endExecution();

    ExecutionStatus combined = ExecutionStatus::OK;
    for (;;) {
        bool joinedAny = false;
        for (uint64_t id : threads.keys()) {
            ptr<Thread> t;
            {
                auto opt = threads.lookup(id);
                if (opt)
                    t = *opt;
            }
            if (!t || !t->domain || t->domain->id() != domainId)
                continue;
            joinedAny = true;
            t->join();
            if (t->result != ExecutionStatus::OK)
                combined = ExecutionStatus::RuntimeError;
            threads.erase(id);
        }
        if (!joinedAny)
            break;
    }
    return combined;
}

ExecutionStatus VM::joinAllThreads(uint64_t skipId)
{
    // Joining everything is the end of execution for the debuggee.  A thread
    // parked in a debugger stop returns from ackAndPark() only when that
    // stop is released -- and a thread released to finish its last
    // statements must not be able to trap on a still-armed breakpoint and
    // park again under this join.  endExecution() closes the gate, then
    // releases the PARK, not the hold: the fail-safe hold stays with the
    // host, as at session end.
    if (stopCoordinator_)
        stopCoordinator_->endExecution();

    ExecutionStatus combined = ExecutionStatus::OK;
    for (;;) {
        auto ids = threads.keys();
        bool joinedAny = false;
        for(uint64_t id : ids) {
            if (skipId != 0 && id == skipId)
                continue;
            joinedAny = true;
            ptr<Thread> t;
            {
                auto opt = threads.lookup(id);
                if (opt)
                    t = *opt;
            }

            if (t) {
                t->join();
                if (t->result != ExecutionStatus::OK)
                    combined = ExecutionStatus::RuntimeError;
            }

            threads.erase(id);
        }
        if (!joinedAny)
            break;
    }
    return combined;
}

bool VM::debugStatementBoundary(Thread& t, CallFrames::iterator frame, bool canNotify)
{
    Chunk* chunk = asFunction(asClosure(frame->closure)->function)->chunk.get();
    const DebugInfo* di = chunk->debugInfo.get();
    if (!di || di->stmts.empty())
        return false;
    const auto off = uint32_t(frame->ip - chunk->code.begin());

    // Refresh the frame's statement-window cache on leaving the cached
    // [start, next) window (fresh frame or a control-flow jump).  A frame's
    // chunk never changes, so the window needs no chunk identity.
    if (off < frame->dbgStmtStart || off >= frame->dbgStmtNext) {
        const int32_t idx = debugLocateStatement(*di, off);
        if (idx < 0) {
            frame->dbgStmtStart = 0xfffffffeu;   // impossible-match sentinel
            frame->dbgStmtNext = di->stmts.front().offset;
            return false;
        }
        frame->dbgStmtStart = di->stmts[idx].offset;
        frame->dbgStmtNext = (size_t(idx) + 1 < di->stmts.size())
                                 ? di->stmts[idx + 1].offset
                                 : uint32_t(chunk->code.size() + 1);
    }
    if (off != frame->dbgStmtStart)
        return false;   // mid-statement: not a boundary
    // FIRE path (rare): re-locate the statement index.
    const int32_t fireIdx = debugLocateStatement(*di, off);
    if (fireIdx < 0 || di->stmts[fireIdx].offset != off)
        return false;
    const uint32_t stmtIdx = uint32_t(fireIdx);

    auto ensureActivation = [&]() -> uint64_t {
        if (frame->activationId == 0)
            frame->activationId = t.nextActivationId++;
        return frame->activationId;
    };

    // One-shot resume suppression: releasing a stop must not immediately
    // re-trap the same (chunk, statement, activation).
    if (t.debugSuppressChunk == chunk && t.debugSuppressStmt == stmtIdx
        && t.debugSuppressActivation == ensureActivation()) {
        t.debugSuppressChunk = nullptr;
        t.debugSuppressStmt = 0xffffffffu;
        t.debugSuppressActivation = 0;
        return false;
    }

    bool hit = false;
    DebugStopReason reason = DebugStopReason::Breakpoint;

    // Breakpoint word, claimed only from a stable (even, unchanged) seqlock
    // snapshot -- edits are legal while we run.
    if (ChunkBreakpoints* bp = chunk->breakpointsRaw.load(std::memory_order_acquire)) {
        if (stmtIdx < bp->count) {
            const uint32_t s1 = bp->seq.load(std::memory_order_acquire);
            if ((s1 & 1u) == 0) {
                const uint32_t w = bp->words[stmtIdx].load(std::memory_order_acquire);
                if (bp->seq.load(std::memory_order_acquire) == s1
                    && (w & ChunkBreakpoints::Enabled) != 0)
                    hit = true;
            }
        }
    }

    // Step predicate, evaluated on the stepping thread only.  Anchored on
    // the ORIGIN FRAME'S ACTIVATION -- never raw frame depth, which a
    // recycled equal depth with a different activation would satisfy
    // wrongly.  The one-shot suppression above already consumed the arming
    // statement, so a loop that returns to the origin statement is a NEW
    // crossing and fires.
    if (!hit && t.debugStepMode != Thread::DebugStepMode::None) {
        const size_t top = t.frames.size() - 1;
        const uint32_t oi = t.debugStepOriginIndex;
        const bool originAlive =
            oi < t.frames.size()
            && t.frames[oi].activationId == t.debugStepActivation;
        // A step must not land inside an asynchronous event-handler
        // dispatch that interposed itself above the origin: scan the frames
        // pushed above the origin index (bounded by depth gained since
        // arming; slow path only).  Continuation-callback frames are NOT
        // excluded -- they execute user closures (map/filter bodies) and
        // are legitimate step landings.
        auto handlerInterposed = [&]() -> bool {
            const size_t base = originAlive ? size_t(oi) + 1 : 0;
            for (size_t i = base; i <= top; ++i)
                if (t.frames[i].isEventHandler)
                    return true;
            return false;
        };
        bool fire = false;
        switch (t.debugStepMode) {
            case Thread::DebugStepMode::In:
                fire = !handlerInterposed();   // next crossing, any depth
                break;
            case Thread::DebugStepMode::Next:
                // Back in the origin activation itself, or the origin has
                // returned/unwound (then the first non-interposed crossing
                // -- the caller, or the next continuation invocation).
                fire = originAlive ? (top == oi) : !handlerInterposed();
                break;
            case Thread::DebugStepMode::Out:
                fire = !originAlive && !handlerInterposed();
                break;
            default: break;
        }
        if (fire) {
            hit = true;
            reason = DebugStopReason::Step;
        }
    }

    if (!hit)
        return false;

    // Publish the stop (bounded lock-free work; the debug worker completes
    // it).  If publication is refused (failed-stop backoff) and no stop is
    // otherwise pending, keep running WITH any armed step intact -- the
    // next crossing retries (disarm only after successful publication).
    const bool began = stopCoordinator().tryBeginAsyncStop(reason, t.id(), chunk,
                                                           stmtIdx, canNotify);
    if (!began && !debugStopRequested())
        return false;
    if (began && reason == DebugStopReason::Step) {
        // The step consumed itself: disarm its thread-local state.  Its
        // paired slow-path demand is released by the WORKER in
        // completeAsyncStop -- releasing it here could drop the demand to
        // zero right after this unnotified RT publication, letting the
        // worker enter its idle wait with the stop pending.  (If a
        // DIFFERENT stop preempted us -- began==false with a stop pending
        // -- the step stays armed and the commit-time sweep cancels it.)
        t.debugStepMode = Thread::DebugStepMode::None;
        t.debugStepActivation = 0;
        t.debugStepOriginIndex = 0;
    }
    const uint64_t act = ensureActivation();
    t.debugSuppressChunk = chunk;
    t.debugSuppressStmt = stmtIdx;
    t.debugSuppressActivation = act;
    return true;
}

void VM::debugStopParkIfRequested()
{
    // Cooperative stop point for Roxal-owned persistent native loops (the
    // dataflow engine's run() drain, the actor queue idle) -- always non-RT.
    if (!debugStopRequested() || !thread)
        return;
    if (thread->dataflowEvalDepth > 0)
        return;   // finish the bounded eval section first
    if (thread->debugExcluded.load(std::memory_order_relaxed))
        return;   // service thread: runs through stops
    stopCoordinator().ackAndPark(*thread);
}

df::DataflowEngine* VM::dataflowEngineForDebug()
{
    return dataflowEngine.get();
}

void VM::requestDomainExit(ExecutionDomain& domain, int code)
{
    // A REPL session outlives any one line.  exit() raised anywhere in it --
    // typed in a line, from one of its actors, carried in from a node it
    // created -- ends the line in flight, never the session: only the
    // session's Repl thread honours IntrLineAbort, and the line's end takes
    // it back off.  Raising IntrExit here would end every actor the session
    // has, and stay raised for every later line.  With no line running there
    // is nothing to end, and a bit left raised would end the next line.
    if (domain.replSession && !domain.lineRunning.load(std::memory_order_acquire))
        return;
    // The code first: whoever sees the bit reads it.
    domain.exitCode.store(code, std::memory_order_release);
    domain.interrupts().fetch_or(domain.replSession
                                     ? uint32_t(ExecutionDomain::IntrLineAbort)
                                     : uint32_t(ExecutionDomain::IntrExit));
    wakeDomainThreads(domain);
}

void VM::transferDomainOutcome(ExecutionDomain& from, ExecutionDomain& owner)
{
    if (&from == &owner)
        return;
    if (&owner == defaultDomain_.get() && embeddedDriverAttached())
        return;
    const uint32_t raised = from.interrupts().load();
    if (raised & ExecutionDomain::IntrRuntimeError) {
        std::string message;
        {
            std::lock_guard<std::mutex> lock(from.errorMutex);
            message = from.errorMessage;
        }
        {
            std::lock_guard<std::mutex> lock(owner.errorMutex);
            if (owner.errorMessage.empty())
                owner.errorMessage = std::move(message);
        }
        owner.interrupts().fetch_or(ExecutionDomain::IntrRuntimeError);
        wakeDomainThreads(owner);
    }
    if (raised & ExecutionDomain::IntrExit)
        requestDomainExit(owner, from.exitCode.load(std::memory_order_acquire));
}

void VM::wakeDomainThreads(const ExecutionDomain& domain)
{
    const uint64_t domainId = domain.id();
    threads.apply([domainId](const std::pair<const uint64_t, ptr<Thread>>& entry){
        if (entry.second && entry.second->domain
            && entry.second->domain->id() == domainId)
            entry.second->wake();
    });
}

void VM::requestExit(int code)
{
    // A program run's own domain, under an embedded driver: exit() ends THAT
    // RUN.  Set its flag, wake its threads, record its code -- the driver's
    // next slice sees the flag, the body returns, the run is handed over,
    // and the finalizer joins the domain.  No process-wide join here (this
    // may well be the driver thread) and no engine stop: the dataflow
    // engine is the host's, not the program's.
    if (embeddedDriverAttached() && thread && thread->domain != defaultDomain_) {
        requestDomainExit(*thread->domain, code);
        return;
    }

    exitCodeValue = code;
    setExitFlag();
    // The process exits: the flag goes on the service domain too, which is
    // what a host thread (the CLI, the REPL loop) reads.
    interrupts_.fetch_or(ExecutionDomain::IntrExit);

    // wake all threads so they can terminate promptly
    threads.apply([](const std::pair<const uint64_t, ptr<Thread>>& entry){
        if (entry.second)
            entry.second->wake();
    });

    ensureDataflowEngineStopped();

    uint64_t currentId = thread ? thread->id() : 0;
    joinAllThreads(currentId);
}
