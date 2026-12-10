#pragma once

#include <functional>
#include <map>
#include <vector>
#include <sstream>
#include <atomic>
#include <future>
#include <condition_variable>
#include <memory>
#include <utility>
#include <ostream>
#include <istream>
#include <fstream>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <algorithm>
#include <array>

#include <core/common.h>
#include <core/AST.h>
#include <core/atomic.h>
#include <core/types.h>
#include "Chunk.h"
#include "Value.h"
#include "ChangeNotifier.h"
#include "OutputRoute.h"
#include "SimpleMarkSweepGC.h"
#include <Eigen/Dense>
#include <Eigen/Geometry>

#ifdef ROXAL_ENABLE_ONNX
// Forward declaration only.  ObjTensor's ORT storage is a std::shared_ptr, whose
// layout is independent of the pointee, and ~shared_ptr does not need the
// complete type either (the deleter is type-erased into the control block at
// construction).  Keeping <onnxruntime_cxx_api.h> out of this header means a
// host linking libroxal.a needs the ROXAL_ENABLE_ONNX macro -- which selects
// WHICH member is declared, and so is ABI-critical -- but not the ONNX Runtime
// headers.  TUs that actually touch an Ort::Value include the real header.
namespace Ort { struct Value; }
#endif


// forward decls
namespace roxal::type {
    struct Type;
}
namespace roxal::ast {
    struct Annotation;
}

namespace df { class Signal; class DataflowEngine; }


namespace roxal {
struct ObjObjectType; // forward
class Thread; // forward declaration for handler threads
struct ObjEventType; // forward
struct ObjEventInstance; // forward
struct ObjFunction; // forward for bound native default values
struct ObjException; // forward

void visitInternedStrings(const std::function<void(ObjString*)>& fn);
void purgeDeadInternedStrings();
}


namespace roxal {

struct UnreleasedObj; // forward declaration


enum class ObjType {
    None = 0,
    BoundMethod,
    BoundNative,
    Closure,
    Function,
    Instance,
    Actor,
    Native,
    Upvalue,
    Future,
    Bool,
    Int,
    Real,
    String,
    Range,
    Type,
    List,
    Dict,
    Orient,
    Vector,
    Matrix,
    Tensor,
    Signal,
    Library,
    ForeignPtr,
    File,
    EventType,
    EventInstance,
    Exception,
    OverloadSet,
    Combinator,
    QtObject,        // qt module: QPointer<QObject> wrapper (defined in the qt module)
    ChangeNotifier,  // lightweight C++ property-change observer (no full dataflow signal)
    JsValue          // dom module (wasm): handle into the browser main thread's JS table
};

/// Returns true if the object type is user-mutable and can hold Value references
/// to other objects (container types relevant for graph isolation checking).
inline bool isMutableRefContainerType(ObjType t) {
    return t == ObjType::List || t == ObjType::Dict || t == ObjType::Instance;
}




#include "ObjControl.h"

#ifdef ROXAL_GC_FORENSICS
// Reports a use of a control block whose object has been torn down, with
// everything known about the death, then aborts so the stack shows the USE.
void roxalForensicViolation(const ObjControl* ctrl, const char* site);
std::atomic<std::uint64_t>& roxalForensicViolationCount();
// How many blocks quarantine has actually retained -- a treatment that never
// fires makes a clean run meaningless.
std::atomic<std::uint64_t>& roxalForensicQuarantineCount();
// How many times the concurrent-writer guard actually ran.
std::atomic<std::uint64_t>& roxalForensicWriterGuardCount();
// The object whose dropReferences() is running on this thread, so a
// violation on a CHILD decRef can name the PARENT whose trace() missed it.
struct RoxalForensicDropCtx { const void* obj; std::uint8_t type; };
RoxalForensicDropCtx& roxalForensicDropCtx();
inline constexpr std::size_t kRoxalForensicBufferSize = 512;
char* roxalForensicBuffer();
inline void roxalForensicCheck(const ObjControl* ctrl, const char* site) {
    if (!ctrl) return;
    if (ctrl->forensicMagic.load(std::memory_order_relaxed) != ObjControl::kMagicAlive)
        roxalForensicViolation(ctrl, site);
}
// Reports a mark-phase verification failure: a LIVE (marked) object still
// holds a strong edge to an object the sweep is about to free, or to one
// already claimed as dying.  This fires at the CAUSE (mark time) rather than
// at the eventual use-after-free, and it names the parent type that lost the
// edge.  `misses` is the count for the whole collection.
// Reports a heap mutation performed while a collection is running -- i.e. by
// a thread the stop-the-world barrier failed to hold.
void roxalForensicMutationDuringCollection(const char* site, const void* obj);
// Records a container about to be freed by its last owner; returns false if
// that address was already recorded (double free, or allocator reuse -- the
// caller's report carries both epochs so they can be told apart).
bool roxalForensicNoteContainerFree(const void* p, std::uint64_t epoch,
                                    unsigned objType, const void* owner,
                                    std::uint64_t& priorEpoch, unsigned& priorType,
                                    const void*& priorOwner);
// Quarantine for CONTAINER allocations (an instance's PropertyMap): retains the
// block instead of freeing it, so its address can never be recycled. Without
// that, a "released twice" report is ambiguous -- a fresh map allocated at the
// address of a freed one looks identical to a genuine double free.
void roxalForensicRetainContainer(void* p, std::size_t bytes);
// Takes ownership of a dead object's block (poisoning it) and returns true;
// the caller must then NOT free it. Returns false if quarantine is off.
bool roxalForensicQuarantine(ObjControl* ctrl, unsigned objType, std::size_t bytes);
void roxalForensicNoteDestroyed(unsigned objType);
// Reports a control pointer that cannot be one: misaligned (every ObjControl
// is at least 4-byte aligned, and wasm TRAPS on a misaligned atomic, which is
// how this fault presents) or obviously out of range. Does NOT dereference it.
void roxalForensicBadPointer(const void* p, const char* site);
// Runs the allocator's self-check; reports (and returns false) if the heap is
// already inconsistent. No-op unless ROXAL_FC_HEAPCHECK and an emmalloc build.
bool roxalForensicHeapCheck(const char* when);
// Two threads inside a mutator for the same object at once.
void roxalForensicConcurrentMutation(const void* obj, unsigned objType,
                                     unsigned long long other,
                                     unsigned long long self,
                                     const char* site);
// RAII: marks this thread as the mutator of `ctrl` and reports an overlap.
struct ForensicWriterGuard {
    ObjControl* c;
    const void* obj; unsigned type; const char* site;
    ForensicWriterGuard(ObjControl* ctrl, const void* o, unsigned t, const char* s);
    ~ForensicWriterGuard();
};
// "d<type>=<count>,..." for every type destroyed so far, most numerous first.
const char* roxalForensicDrainHistogram();
void roxalForensicMarkMiss(const char* kind,
                           const void* parentObj, unsigned parentType,
                           const void* childObj, unsigned childType,
                           const ObjControl* childCtrl,
                           unsigned long long epoch, unsigned long long misses,
                           unsigned long long parentTracedEpoch);
// Runtime switches so one build can bisect the instrument itself:
//   bit0 = validity checks, bit1 = poison-at-teardown, bit2 = death provenance,
//   bit3 = mark verification (live-parent -> dying-child sweep, expensive)
std::atomic<std::uint32_t>& roxalForensicFlags();
inline bool roxalForensicOn(std::uint32_t bit) {
    return (roxalForensicFlags().load(std::memory_order_relaxed) & bit) != 0;
}
#define ROXAL_FC_CHECKS 1u
#define ROXAL_FC_POISON 2u
#define ROXAL_FC_PROV   4u
#define ROXAL_FC_VERIFY 8u
// Diagnostic bisection: sweep normally but NEVER reclaim -- unmarked objects
// are left fully alive (leaked) instead of being retired, dropped and freed.
// If a fault disappears under this, the freed memory was still referenced by
// something the collector cannot see; if it persists, the corruption does not
// come from reclaiming swept objects at all.
#define ROXAL_FC_LEAK   16u
// Quarantine: freed object blocks are poisoned and held instead of returned
// to the allocator; when a block is finally released its poison is verified.
// A modified block means something WROTE THROUGH A STALE POINTER after the
// object died -- and the report names the dead object's type, which points at
// whoever still held a reference to it.
#define ROXAL_FC_QUARANTINE 32u
// A/B probe: suppress ~ObjJsValue's deferred JS "release handle" op when it
// runs OFF the VM thread (i.e. on the collector during a reclaim drain). That
// path proxies work to the browser main thread from inside the drain; if the
// crash disappears under this bit, that is the writer.
#define ROXAL_FC_NO_JS_RELEASE 64u
// Records a histogram of the ObjTypes destroyed by each reclaim drain, so two
// environments running the SAME program can be compared: a type present in the
// crashing one and absent in the surviving one is the lead.
#define ROXAL_FC_DRAINLOG 128u
// A/B: install NO store change-observers. Those callbacks live in GC objects
// (ChangeNotifier) that the reclaim drain destroys, while the engine/actor
// thread can be invoking them -- destroying a std::function mid-call frees the
// lambda's storage under the caller. If the crash disappears under this bit,
// that is the writer.
#define ROXAL_FC_NO_STORE_OBS 256u
// Make the first forensic violation FATAL, so the browser/runtime produces a
// stack at the offending call rather than a report read after the fact.
#define ROXAL_FC_FATAL 512u
// Validate the ALLOCATOR'S OWN structures at collection boundaries (needs a
// -sMALLOC=emmalloc build). Validating on every malloc is far too slow for the
// IDE to boot; at boundaries it is affordable and still answers the question
// that matters: is the heap already inconsistent BEFORE this collection, or
// does the drain break it?
#define ROXAL_FC_HEAPCHECK 1024u
#define ROXAL_FORENSIC_CHECK(ctrl, site) \
    do { if (roxalForensicOn(ROXAL_FC_CHECKS)) roxalForensicCheck((ctrl), (site)); } while (0)
#else
#define ROXAL_FORENSIC_CHECK(ctrl, site) ((void)0)
#endif

struct Obj {
    Obj() : type(ObjType::None), control(nullptr) {}
    virtual ~Obj() {}

    ObjType type;
    ObjControl* control;


    ValueType valueType() const;

    virtual void trace(ValueVisitor& visitor) const = 0;
    // Release strong Value references owned by the object without destroying
    // it. The GC invokes this to break cycles before routing the object
    // through the existing unref queue, and builtin modules reuse it during
    // manual teardown.
    virtual void dropReferences();
    // One-shot wrapper for the two AUTOMATIC drop paths (refcount
    // zero-crossing and the reclaimer's queue drain).  Explicit teardown
    // calls dropReferences() directly.
    void dropReferencesOnce();

    virtual unique_ptr<Obj, UnreleasedObj> clone(roxal::ptr<CloneContext> ctx) const = 0; // deep copy preserving structure
    virtual unique_ptr<Obj, UnreleasedObj> shallowClone() const; // shallow copy (copies property slots, not children); returns nullptr for types that don't support it

    // Dynamic property/method dispatch hooks. Default: not handled (return false),
    // so the GetProp/SetProp/Invoke catch-all proceeds to its normal "no such
    // property/method" error. A wrapper Obj (e.g. the qt module's QObject handle)
    // overrides these to route arbitrary names to native code. Implementations may
    // throw std::exception to signal a (catchable) Roxal error; the catch-all call
    // sites convert that via raiseException(), mirroring callNativeFn.
    // `self` is the receiver Value wrapping this Obj — needed so a getter can
    // return a bound callable for method-like names (Roxal methods are func-typed
    // members: `a.m(x)` looks up `a.m` then calls it).
    virtual bool tryGetDynamicProperty(const Value& self, const ustring& name, Value& out) { (void)self; (void)name; (void)out; return false; }
    virtual bool trySetDynamicProperty(const ustring& name, const Value& value) { (void)name; (void)value; return false; }
    virtual bool tryInvokeDynamicMethod(const ustring& name, const Value* args, int argCount, Value& out) { (void)name; (void)args; (void)argCount; (void)out; return false; }

    // MVCC: throws if this object is a frozen clone (const snapshot).
    // Call at the top of every mutation method to prevent const violations
    // that bypass the Value-level const bit (e.g. builtin method dispatch).
    inline void ensureMutable() const {
        if (control->snapshotToken)
            throw std::runtime_error("Cannot mutate const value");
    }

    // MVCC: save current state into the version chain before mutation.
    // Only call when activeSnapshotCount > 0.
    void saveVersion();

    // MVCC: free version chain entries and release SnapshotToken.
    // Called from dropReferences() during object destruction.
    void cleanupMVCC();

    // MVCC: trim version chain entries that no active snapshot can observe.
    // Keeps the newest entry with epoch <= minEpoch as a floor version.
    // If minEpoch == UINT64_MAX (no active snapshots), clears the entire chain.
    // Called from GC sweep when all threads are at a safepoint.
    void trimVersionChain(uint64_t minEpoch);

    virtual void write(std::ostream& out, roxal::ptr<SerializationContext> ctx = nullptr) const = 0;
    virtual void read(std::istream& in, roxal::ptr<SerializationContext> ctx = nullptr) = 0;

    inline void incRef()
    {
#if defined(ROXAL_GC_FORENSICS) && !defined(ROXAL_GC_FORENSICS_FIELDS_ONLY)
        if (roxalForensicOn(ROXAL_FC_CHECKS) &&
            (reinterpret_cast<std::uintptr_t>(control) & 3u))
            roxalForensicBadPointer(control, "incRef");
#endif
        control->strong.fetch_add(1,std::memory_order_relaxed);
    }

    // Atomically increment strong count only if currently > 0.
    // Returns true on success (caller now holds a strong ref).
    // Returns false if the object is already dying (strong == 0).
    inline bool tryIncRef()
    {
        ROXAL_FORENSIC_CHECK(control, "tryIncRef");
        int32_t prev = control->strong.load(std::memory_order_relaxed);
        while (prev > 0) {
            if (control->strong.compare_exchange_weak(prev, prev + 1,
                    std::memory_order_relaxed, std::memory_order_relaxed))
                return true;
        }
        return false;
    }

    void decRef();

    inline void incWeak()
    {
        control->weak.fetch_add(1,std::memory_order_relaxed);
    }

    inline void decWeak()
    {
        // release + acquire-on-zero: same death protocol as Obj::decRef,
        // guarding the control block's storage
        if (control->weak.fetch_sub(1, refReleaseOrder) == 1) {
            std::atomic_thread_fence(std::memory_order_acquire);
            delete[] reinterpret_cast<char*>(control);
        }
    }



    #ifdef DEBUG_TRACE_MEMORY
    static atomic_map<Obj*, std::string> allocatedObjs;
    #endif
};

template<typename T>
inline void delObj(T* o);

// MVCC snapshot functions

/// Create a frozen snapshot of a mutable value (T → const T).
/// Shallow-clones the root object, allocates a SnapshotToken, sets ConstMask.
/// Returns the original value unchanged if it's already const or not a reference type.
Value createFrozenSnapshot(const Value& v);

/// Check whether all mutable interior objects reachable from \p root are
/// exclusively owned by the graph (no external aliases).  The root itself
/// is excluded — the caller verifies sole-ownership separately.
bool isIsolatedGraph(Obj* root);

/// Resolve a child value read through a frozen parent.
/// For primitives, returns the value directly.
/// For reference types, materializes a frozen clone at the parent's snapshot epoch,
/// caching it back into the parent's property slot via `cacheSlot` (if non-null).
/// Uses the SnapshotToken's cloneMap for alias/cycle preservation.
Value resolveConstChild(const Value& child, SnapshotToken* token, Value* cacheSlot = nullptr);

struct UnreleasedObj {
    template<typename T>
    void operator()(T* p) const {
        if (p != nullptr)
            throw std::runtime_error("newObj unique_ptr destroyed without releasing");
    }
};

// newObj returns a unique_ptr whose deleter throws if the pointer is not
// released before destruction. The caller must transfer ownership to
// Value::objVal() before the unique_ptr goes out of scope.

// For debug builds, we include the function name, file & line number
#ifdef DEBUG_BUILD
template<typename T, typename... Args>
inline unique_ptr<T, UnreleasedObj> newObj(const std::string& name, const std::string& filename, int lineNumber, Args&&... args) {
    // Allocate one contiguous block for control and object, ensuring proper alignment for T.
    constexpr std::size_t alignT = alignof(T);
    const std::size_t total = sizeof(ObjControl) + sizeof(T) + alignT - 1; // extra space for alignment adjustment
    char* mem = new char[total];

    // Place control at the start
    ObjControl* ctrl = new (mem) ObjControl();

    // Compute an aligned address for T immediately after ObjControl
    std::uintptr_t base = reinterpret_cast<std::uintptr_t>(mem);
    std::uintptr_t unaligned = base + sizeof(ObjControl);
    std::uintptr_t aligned = (unaligned + (alignT - 1)) & ~(static_cast<std::uintptr_t>(alignT) - 1);
    T* o = new (reinterpret_cast<void*>(aligned)) T(std::forward<Args>(args)...);

    ctrl->strong = 0;
    ctrl->weak   = 1;   // implicit weak ref representing strong refs
    // Relaxed: the object is unpublished until the returned Value crosses a
    // synchronized channel; a plain assignment here would be a seq_cst store
    // (full fence) on the allocation hot path now that obj is atomic.
    ctrl->obj.store(o, std::memory_order_relaxed);
    ctrl->allocationSize = static_cast<std::uint64_t>(total);
    ctrl->collecting.store(false, std::memory_order_relaxed);
    ctrl->dropClaimed.store(false, std::memory_order_relaxed);
    ctrl->markEpoch.store(0uLL, std::memory_order_relaxed);
    o->control   = ctrl;

    SimpleMarkSweepGC::instance().registerAllocation(ctrl);

    // In debug builds, verify alignment to catch subtle UB early
    debug_assert_msg(reinterpret_cast<std::uintptr_t>(o) % alignT == 0, "newObj produced misaligned object memory");

    #ifdef DEBUG_TRACE_MEMORY
    if (Obj::allocatedObjs.containsKey(o))
        throw std::runtime_error("new Obj* yielded address already allocated: " + toString(o));
    Obj::allocatedObjs.store(o, name + " @ " + filename + ":" + std::to_string(lineNumber));
    #endif

    return unique_ptr<T, UnreleasedObj>(o);
}
#else
template<typename T, typename... Args>
inline unique_ptr<T, UnreleasedObj> newObj(Args&&... args) {
    // Allocate one contiguous block for control and object, ensuring proper alignment for T.
    constexpr std::size_t alignT = alignof(T);
    const std::size_t total = sizeof(ObjControl) + sizeof(T) + alignT - 1; // extra space for alignment adjustment
    char* mem = new char[total];

    // Place control at the start
    ObjControl* ctrl = new (mem) ObjControl();

    // Compute an aligned address for T immediately after ObjControl
    std::uintptr_t base = reinterpret_cast<std::uintptr_t>(mem);
    std::uintptr_t unaligned = base + sizeof(ObjControl);
    std::uintptr_t aligned = (unaligned + (alignT - 1)) & ~(static_cast<std::uintptr_t>(alignT) - 1);
    T* o = new (reinterpret_cast<void*>(aligned)) T(std::forward<Args>(args)...);

    ctrl->strong = 0;
    ctrl->weak   = 1;   // implicit weak ref representing strong refs
    // Relaxed: the object is unpublished until the returned Value crosses a
    // synchronized channel; a plain assignment here would be a seq_cst store
    // (full fence) on the allocation hot path now that obj is atomic.
    ctrl->obj.store(o, std::memory_order_relaxed);
    ctrl->allocationSize = static_cast<std::uint64_t>(total);
    ctrl->collecting.store(false, std::memory_order_relaxed);
    ctrl->dropClaimed.store(false, std::memory_order_relaxed);
    ctrl->markEpoch.store(0uLL, std::memory_order_relaxed);
    o->control   = ctrl;

    SimpleMarkSweepGC::instance().registerAllocation(ctrl);

    #ifdef DEBUG_TRACE_MEMORY
    if (Obj::allocatedObjs.containsKey(o))
        throw std::runtime_error("new Obj* yielded address already allocated: " + toString(o));
    Obj::allocatedObjs.store(o, "");
    #endif

    return unique_ptr<T, UnreleasedObj>(o);
}
#endif

template<typename T>
inline void delObj(T* o) {
    #ifdef DEBUG_TRACE_MEMORY
    if (!Obj::allocatedObjs.containsKey(o))
        throw std::runtime_error("delete for unallocated Obj* "+toString(o)+" :"+objTypeName(o));
    Obj::allocatedObjs.erase(o);
    #endif
    ObjControl* ctrl = o->control;
#if defined(ROXAL_GC_FORENSICS) && !defined(ROXAL_GC_FORENSICS_FIELDS_ONLY)
    const unsigned deadType = static_cast<unsigned>(o->type);
    const std::size_t deadBytes = ctrl ? ctrl->allocationSize : 0;
#endif
    SimpleMarkSweepGC::instance().unregisterAllocation(ctrl);
    o->~T();
    if (ctrl->weak.fetch_sub(1, refReleaseOrder) == 1) {
        std::atomic_thread_fence(std::memory_order_acquire);
#if defined(ROXAL_GC_FORENSICS) && !defined(ROXAL_GC_FORENSICS_FIELDS_ONLY)
        if (roxalForensicQuarantine(ctrl, deadType, deadBytes))
            return;   // quarantine owns the block now
#endif
        delete[] reinterpret_cast<char*>(ctrl);
    }
}

inline std::ostream& operator<<(std::ostream& out, const Obj* obj)
{
    out << std::hex << uint64_t(obj) << std::dec;
    return out;
}

inline std::string toString(Obj* obj)
{
    std::stringstream ss;
    ss << obj;
    return ss.str();
}


inline ObjType objType(const Value& v) { return v.asObj() ? v.asObj()->type : ObjType::None; }
inline bool isObjType(const Value& v, ObjType type)
{
    if (!v.isObj()) return false;
    Obj* o = v.asObj();
    return o != nullptr && o->type == type;
}


std::string objToString(const Value& v);

bool objsEqual(const Value& l, const Value& r);
std::string objTypeName(Obj* obj);


//
// Boxed built-in primitives (bool, byte, int, real, type)

struct ObjPrimitive : public Obj
{
    ObjPrimitive(bool b) { type=ObjType::Bool; as.boolean = b; }
    ObjPrimitive(double r) { type=ObjType::Real; as.real = r; }
    ObjPrimitive(int64_t i) { type=ObjType::Int; as.integer = i; }
    ObjPrimitive(ValueType bt) { type=ObjType::Type; as.btype = bt; }

    ValueType valueType() const {
        switch (type) {
            case ObjType::Bool: return ValueType::Bool;
            case ObjType::Int: return ValueType::Int;
            case ObjType::Real: return ValueType::Real;
            case ObjType::Type: return ValueType::Type;
            default:
            #ifdef DEBUG_BUILD
              throw std::runtime_error("Unsupported ObjPrimitive Type "+std::to_string(int(type)));
            #else
              return ValueType::Nil;
            #endif
        }
    }

    bool isBool() const { return type==ObjType::Bool; }
    bool isInt() const { return type==ObjType::Int; }
    bool isReal() const { return type==ObjType::Real; }
    bool isType() const { return type==ObjType::Type; }

    union {
        bool boolean;
        double real;
        int64_t integer;
        ValueType btype;
    } as;

    unique_ptr<Obj, UnreleasedObj> clone(roxal::ptr<CloneContext> ctx) const override;

    void write(std::ostream& out, roxal::ptr<SerializationContext> ctx = nullptr) const override;
    void read(std::istream& in, roxal::ptr<SerializationContext> ctx = nullptr) override;

    void trace(ValueVisitor& visitor) const override { (void)visitor; }
};

inline bool isObjPrimitive(const Value& v)
{
    if (!v.isObj())
        return false;
    ObjType t = objType(v);
    if (t == ObjType::Bool || t == ObjType::Int || t == ObjType::Real)
        return true;
    if (t == ObjType::Type)
        return dynamic_cast<ObjPrimitive*>(v.asObj()) != nullptr;
    return false;
}
inline ObjPrimitive* asObjPrimitive(const Value& v) { return static_cast<ObjPrimitive*>(v.asObj()); }

inline unique_ptr<ObjPrimitive, UnreleasedObj> newBoolObj(bool b) {
#ifdef DEBUG_BUILD
    return newObj<ObjPrimitive>(__func__, __FILE__, __LINE__, b);
#else
    return newObj<ObjPrimitive>(b);
#endif
}

inline unique_ptr<ObjPrimitive, UnreleasedObj> newIntObj(int64_t i) {
#ifdef DEBUG_BUILD
    return newObj<ObjPrimitive>(__func__, __FILE__, __LINE__, i);
#else
    return newObj<ObjPrimitive>(i);
#endif
}

inline unique_ptr<ObjPrimitive, UnreleasedObj> newRealObj(double r) {
#ifdef DEBUG_BUILD
    return newObj<ObjPrimitive>(__func__, __FILE__, __LINE__, r);
#else
    return newObj<ObjPrimitive>(r);
#endif
}

inline unique_ptr<ObjPrimitive, UnreleasedObj> newTypeObj(ValueType t) {
#ifdef DEBUG_BUILD
    return newObj<ObjPrimitive>(__func__, __FILE__, __LINE__, t);
#else
    return newObj<ObjPrimitive>(t);
#endif
}




//
// string

struct ObjString : public Obj
{
    ObjString();
    ObjString(const ustring& us);
    virtual ~ObjString();

    ustring s;
    // internKey is the value stored in the intern table; hash caches ICU hashCode().
    uint64_t internKey;
    int32_t hash;

    // number of 16bit Unicode code units
    int32_t length() const { return s.length(); }

    unique_ptr<Obj, UnreleasedObj> clone(roxal::ptr<CloneContext> ctx) const override { return unique_ptr<Obj, UnreleasedObj>(const_cast<ObjString*>(this)); } // strings are interned/immutable

    void write(std::ostream& out, roxal::ptr<SerializationContext> ctx = nullptr) const override;
    void read(std::istream& in, roxal::ptr<SerializationContext> ctx = nullptr) override;

    // Elements are Unicode code units (not code points or characters)
    Value index(const Value& i) const;

    std::string toStdString() const
      { std::string ss; s.toUTF8String(ss); return ss; }

    void trace(ValueVisitor& visitor) const override { (void)visitor; }
};


inline bool isString(const Value& v) { return isObjType(v, ObjType::String); }
inline ObjString* asStringObj(const Value& v) { return static_cast<ObjString*>(v.asObj()); }
inline ustring asUString(const Value& v) { return asStringObj(v)->s; }

// allocate new ObjString on heap and copy s (or return existing interned string).
// If wasInterned is non-null and the string was found in the intern table,
// *wasInterned is set to true and the returned object has an extra strong ref
// (via tryIncRef) that the caller must compensate for.
unique_ptr<ObjString, UnreleasedObj> newObjString(const ustring& s, bool* wasInterned = nullptr);
void updateInternedString(ObjString* obj, const ustring& newVal);

std::string objStringToString(const ObjString* os);




//
// range

struct ObjRange : public Obj
{
    ObjRange(); // empty range
    ObjRange(const Value& start, const Value& stop, const Value& step, bool closed);
    virtual ~ObjRange() {}

    Value start;
    Value stop;
    Value step;
    bool closed;

    unique_ptr<Obj, UnreleasedObj> clone(roxal::ptr<CloneContext> ctx) const override;

    void write(std::ostream& out, roxal::ptr<SerializationContext> ctx = nullptr) const override;
    void read(std::istream& in, roxal::ptr<SerializationContext> ctx = nullptr) override;

    // length can depend on target length due to use of -ve offsets from end
    int32_t length(int32_t targetLen) const;

    // valid only if start & stop are positive (and stop must be supplied, -1 otherwise)
    int32_t length() const;

    // map index in range to values in range
    //  if targetLenb specified (not -1) it then
    //  range is interpreted as over a target of that length, with
    //   special case of start,stop being negative being interpreted
    //   as counting back the end of the target
    //  e.g. if target is list 3 elemnent list and range is [1:] then
    //   targetIndex(1) = 2
    int32_t targetIndex(int32_t index, int32_t targetLen=-1) const;

    void trace(ValueVisitor& visitor) const override;
    void dropReferences() override;
};


inline bool isRange(const Value& v) { return isObjType(v, ObjType::Range); }
inline ObjRange* asRange(const Value& v) { return static_cast<ObjRange*>(v.asObj()); }

unique_ptr<ObjRange, UnreleasedObj> newRangeObj(); // empty range
unique_ptr<ObjRange, UnreleasedObj> newRangeObj(const Value& start, const Value& stop, const Value& step, bool closed);

std::string objRangeToString(const ObjRange* r);





//
// list

struct ObjList : public Obj
{
    // A list selects one of two internal storage representations. A list that
    // holds only `byte` elements keeps them packed as raw octets
    // (std::vector<uint8_t>, 1 byte each). Writing any non-byte value unpacks
    // it to the boxed form (std::vector<Value>, one 64-bit Value each). The
    // representation is invisible to Roxal semantics: reads always return the
    // element as it was stored, and no operation errors because of it. The
    // transition is one-way for element-wise mutation; bulk replacement and
    // construction (setElements/read/slice/concat) re-evaluate packability.
    enum class Repr : uint8_t { Boxed, PackedByte };

    // Fresh empty lists start packed-capable (an empty list of bytes).
    ObjList() : packed_(make_ptr<std::vector<uint8_t>>()) { type = ObjType::List; }
    ObjList(const ObjRange* r);
    virtual ~ObjList() {}

    int32_t length() const {
        return repr_ == Repr::PackedByte
            ? static_cast<int32_t>(packed_->size())
            : static_cast<int32_t>(elts_->size());
    }
    bool empty() const {
        return repr_ == Repr::PackedByte ? packed_->empty() : elts_->empty();
    }

    // Element access by integer index (no bounds-check Value wrapping)
    Value getElement(size_t i) const {
        return repr_ == Repr::PackedByte
            ? Value::byteVal(packed_->at(i))
            : elts_->at(i);
    }
    void setElement(size_t i, const Value& v);  // MVCC-guarded

    // Element access by Value index (with bounds checking and slice support)
    Value index(const Value& i) const;
    void setIndex(const Value& i, const Value& v);

    // Bulk access: returns a snapshot copy of the elements (boxed) vector
    std::vector<Value> getElements() const;
    // Bulk replace: sets all elements from a plain vector (packing detection point)
    void setElements(const std::vector<Value>& v);  // MVCC-guarded

    // Packed-bytes representation introspection and bulk transfer.
    bool isPackedBytes() const { return repr_ == Repr::PackedByte; }
    // Raw packed buffer for consumer fast paths; nullptr when the list is boxed.
    const std::vector<uint8_t>* packedBytes() const {
        return repr_ == Repr::PackedByte ? packed_.get() : nullptr;
    }
    // Producer path: bulk-replace contents with a raw byte buffer (stays packed).
    void adoptPackedBytes(std::vector<uint8_t>&& b);  // MVCC-guarded
    // Move the raw byte buffer out, leaving the list packed-empty. Requires the
    // caller to have verified sole ownership of the storage (control->strong and
    // packed_.use_count()); used for zero-copy transfer into a tensor.
    std::vector<uint8_t> stealPackedBytes();  // MVCC-guarded

    // Capacity
    void reserve(size_t n);

    // List operations (in-place)
    void concatenate(const ObjList* other);  // Concatenate other list to this list (extend)
    void append(const Value& value);         // Append value as a single element
    void insertAt(int64_t index, const Value& value);  // Insert value before index (Python-style; clamps out-of-range)
    Value removeAt(int64_t index);           // Remove and return element at index (pop); throws if out of range
    bool removeValue(const Value& value, bool strict = false);  // Remove first element equal to value; returns whether found
    void set(const ObjList* other);          // Shallow copy from other list

    bool equals(const ObjList* other) const;  // Deep equality comparison

    // Replace element at index without MVCC guards (for frozen snapshot caching)
    void cacheElement(int64_t index, const Value& val);

    unique_ptr<Obj, UnreleasedObj> clone(roxal::ptr<CloneContext> ctx) const override;
    unique_ptr<Obj, UnreleasedObj> shallowClone() const override;

    void write(std::ostream& out, roxal::ptr<SerializationContext> ctx = nullptr) const override;
    void read(std::istream& in, roxal::ptr<SerializationContext> ctx = nullptr) override;

    void trace(ValueVisitor& visitor) const override;
    void dropReferences() override;

private:
    Repr repr_ = Repr::PackedByte;
    ptr<std::vector<Value>> elts_;      // active iff repr_ == Boxed
    ptr<std::vector<uint8_t>> packed_;  // active iff repr_ == PackedByte

    bool packed() const { return repr_ == Repr::PackedByte; }

    // Repr-aware copy-on-write: copies whichever storage vector is shared.
    void ensureUniqueStorage() {
        if (repr_ == Repr::PackedByte) {
            if (packed_.use_count() > 1)
                packed_ = make_ptr<std::vector<uint8_t>>(*packed_);
        } else {
            if (elts_.use_count() > 1)
                elts_ = make_ptr<std::vector<Value>>(*elts_);
        }
    }

    // Transition packed -> boxed by boxing every byte into a fresh elts_ vector.
    // Must be called inside a mutator's MVCC bracket. Builds a new elts_ rather
    // than mutating packed_ in place, so version snapshots sharing the old
    // packed_ buffer remain valid.
    void unpack() {
        if (repr_ != Repr::PackedByte)
            return;
        auto boxed = make_ptr<std::vector<Value>>();
        boxed->reserve(packed_->size());
        for (uint8_t b : *packed_)
            boxed->push_back(Value::byteVal(b));
        elts_ = std::move(boxed);
        packed_.reset();
        repr_ = Repr::Boxed;
    }

    // True iff every element is a byte (an empty vector counts as packable).
    static bool allBytes(const std::vector<Value>& v) {
        for (const auto& e : v)
            if (!e.isByte())
                return false;
        return true;
    }
};


inline bool isList(const Value& v) { return isObjType(v, ObjType::List); }
inline ObjList* asList(const Value& v) { return static_cast<ObjList*>(v.asObj()); }

unique_ptr<ObjList, UnreleasedObj> newListObj();
unique_ptr<ObjList, UnreleasedObj> newListObj(const ObjRange* r);
unique_ptr<ObjList, UnreleasedObj> newListObj(const std::vector<Value>& elts);
unique_ptr<ObjList, UnreleasedObj> newListObj(std::vector<uint8_t>&& bytes);

std::string objListToString(const ObjList* ol);



//
// dict

struct ObjDict : public Obj
{
    struct ValueComparitor
    {
        using is_transparent = std::true_type;

        // standard comparison (between two instances of Type)
        bool operator()(const Value& lhs, const Value& rhs) const { return less(lhs, rhs).asBool(); }
    };

    struct DictData {
        std::map<Value,Value,ValueComparitor> entries;
        std::vector<Value> m_keys;
    };

    ObjDict() : data_(make_ptr<DictData>()) { type = ObjType::Dict; }
    virtual ~ObjDict() {}

    int32_t length() const {
        return data_->m_keys.size();
    }

    bool contains(const Value& key) const {
        return (data_->entries.find(key) != data_->entries.end());
    }

    Value at(const Value& key) const {
        auto it = data_->entries.find(key);
        if (it != data_->entries.end())
            return it->second;
        return Value::nilVal();
    }

    std::vector<Value> keys() const {
        return data_->m_keys;
    }

    std::vector<std::pair<Value,Value>> items() const {
        std::vector<std::pair<Value,Value>> keyvalues {};
        // can't just iterate over the entries directly, as we want to preserve order according to m_keys
        for(auto it=data_->m_keys.cbegin(); it!=data_->m_keys.cend(); it++)
            keyvalues.push_back(std::pair<Value,Value>(*it,data_->entries.at(*it)));
        return keyvalues;
    }

    // Bounded enumeration: at most maxItems leading entries (insertion order).
    // For bounded-work consumers (debugger previews, later DAP variable
    // paging) that must not copy -- or refcount-touch -- an entire huge dict
    // the way items()/keys() do.
    std::vector<std::pair<Value,Value>> itemsPrefix(size_t maxItems) const {
        return itemsRange(0, maxItems);
    }

    // Bounded page [start, start+maxItems) in insertion order -- the
    // debugger's paged variables view: a huge dict costs O(page), never
    // O(n).
    std::vector<std::pair<Value,Value>> itemsRange(size_t start, size_t maxItems) const {
        std::vector<std::pair<Value,Value>> keyvalues {};
        const auto& order = data_->m_keys;
        if (start >= order.size())
            return keyvalues;
        const size_t end = std::min(start + maxItems, order.size());
        keyvalues.reserve(end - start);
        for (size_t i = start; i < end; ++i)
            keyvalues.push_back(std::pair<Value,Value>(order[i], data_->entries.at(order[i])));
        return keyvalues;
    }

    void store(const Value& key, const Value& val);   // MVCC-guarded
    void erase(const Value& key);                      // MVCC-guarded

    // Replace value for existing key without MVCC guards (for frozen snapshot caching)
    void cacheValue(const Value& key, const Value& val) {
        ensureUnique();
        auto it = data_->entries.find(key);
        if (it != data_->entries.end())
            it->second = val;
    }

    void set(const ObjDict* other); // Shallow copy from other dict

    bool equals(const ObjDict* other) const;  // Deep equality comparison

    unique_ptr<Obj, UnreleasedObj> clone(roxal::ptr<CloneContext> ctx) const override;
    unique_ptr<Obj, UnreleasedObj> shallowClone() const override;

    void write(std::ostream& out, roxal::ptr<SerializationContext> ctx = nullptr) const override;
    void read(std::istream& in, roxal::ptr<SerializationContext> ctx = nullptr) override;

    void trace(ValueVisitor& visitor) const override;
    void dropReferences() override;

private:
    ptr<DictData> data_;
    void ensureUnique() {
        if (data_.use_count() > 1)
            data_ = make_ptr<DictData>(*data_);
    }
};


inline bool isDict(const Value& v) { return isObjType(v, ObjType::Dict); }
inline ObjDict* asDict(const Value& v) { return static_cast<ObjDict*>(v.asObj()); }

unique_ptr<ObjDict, UnreleasedObj> newDictObj();
unique_ptr<ObjDict, UnreleasedObj> newDictObj(const std::vector<std::pair<Value,Value>>& entries);

std::string objDictToString(const ObjDict* od);



//
// vector

struct ObjVector : public Obj
{
    ObjVector() : vec_(make_ptr<Eigen::VectorXd>()) { type = ObjType::Vector; }
    ObjVector(const Eigen::VectorXd& values);
    ObjVector(int32_t size);
    virtual ~ObjVector() {}

    int32_t length() const { return vec_->size(); }

    Value index(const Value& i) const;
    void setIndex(const Value& i, const Value& v);

    bool equals(const ObjVector* other, double eps = 1e-15) const;

    void set(const ObjVector* other); // Shallow copy from other vector

    // COW accessors
    const Eigen::VectorXd& vec() const { return *vec_; }
    Eigen::VectorXd& vecMut();  // MVCC-guarded

    unique_ptr<Obj, UnreleasedObj> clone(roxal::ptr<CloneContext> ctx) const override;
    unique_ptr<Obj, UnreleasedObj> shallowClone() const override;

    void write(std::ostream& out, roxal::ptr<SerializationContext> ctx = nullptr) const override;
    void read(std::istream& in, roxal::ptr<SerializationContext> ctx = nullptr) override;

    void trace(ValueVisitor& visitor) const override { (void)visitor; }

private:
    ptr<Eigen::VectorXd> vec_;
    void ensureUnique() {
        if (vec_.use_count() > 1)
            vec_ = make_ptr<Eigen::VectorXd>(*vec_);
    }
};

inline bool isVector(const Value& v) { return isObjType(v, ObjType::Vector); }
inline ObjVector* asVector(const Value& v) { return static_cast<ObjVector*>(v.asObj()); }

unique_ptr<ObjVector, UnreleasedObj> newVectorObj();
unique_ptr<ObjVector, UnreleasedObj> newVectorObj(int32_t size);
unique_ptr<ObjVector, UnreleasedObj> newVectorObj(const Eigen::VectorXd& values);

std::string objVectorToString(const ObjVector* ov);


//
// matrix

struct ObjMatrix : public Obj
{
    ObjMatrix() : mat_(make_ptr<Eigen::MatrixXd>()) { type = ObjType::Matrix; }
    ObjMatrix(const Eigen::MatrixXd& values);
    ObjMatrix(int32_t rows, int32_t cols);
    virtual ~ObjMatrix() {}

    int32_t rows() const { return mat_->rows(); }
    int32_t cols() const { return mat_->cols(); }

    // single index returns a row (or range of rows)
    Value index(const Value& row) const;
    // two indices return an element, vector or submatrix depending on
    // whether row and/or col are ranges
    Value index(const Value& row, const Value& col) const;

    // assign to row(s) (or submatrix if range supplied)
    void setIndex(const Value& row, const Value& value);
    // assign to element, row/column vector or submatrix
    void setIndex(const Value& row, const Value& col, const Value& value);

    bool equals(const ObjMatrix* other, double eps = 1e-15) const;

    void set(const ObjMatrix* other); // Shallow copy from other matrix

    // COW accessors
    const Eigen::MatrixXd& mat() const { return *mat_; }
    Eigen::MatrixXd& matMut();  // MVCC-guarded

    unique_ptr<Obj, UnreleasedObj> clone(roxal::ptr<CloneContext> ctx) const override;
    unique_ptr<Obj, UnreleasedObj> shallowClone() const override;

    void write(std::ostream& out, roxal::ptr<SerializationContext> ctx = nullptr) const override;
    void read(std::istream& in, roxal::ptr<SerializationContext> ctx = nullptr) override;

    void trace(ValueVisitor& visitor) const override { (void)visitor; }

private:
    ptr<Eigen::MatrixXd> mat_;
    void ensureUnique() {
        if (mat_.use_count() > 1)
            mat_ = make_ptr<Eigen::MatrixXd>(*mat_);
    }
};

inline bool isMatrix(const Value& v) { return isObjType(v, ObjType::Matrix); }
inline ObjMatrix* asMatrix(const Value& v) { return static_cast<ObjMatrix*>(v.asObj()); }

unique_ptr<ObjMatrix, UnreleasedObj> newMatrixObj();
unique_ptr<ObjMatrix, UnreleasedObj> newMatrixObj(int32_t rows, int32_t cols);
unique_ptr<ObjMatrix, UnreleasedObj> newMatrixObj(const Eigen::MatrixXd& values);

std::string objMatrixToString(const ObjMatrix* om);


//
// orient (3D orientation, backed by unit quaternion)

struct ObjOrient : public Obj
{
    ObjOrient() : quat_(make_ptr<Eigen::Quaterniond>(Eigen::Quaterniond::Identity())) { type = ObjType::Orient; }
    ObjOrient(const Eigen::Quaterniond& q);
    virtual ~ObjOrient() {}

    bool equals(const ObjOrient* other, double eps = 1e-12) const;

    void set(const ObjOrient* other);

    // COW accessors
    const Eigen::Quaterniond& quat() const { return *quat_; }
    Eigen::Quaterniond& quatMut();  // MVCC-guarded

    unique_ptr<Obj, UnreleasedObj> clone(roxal::ptr<CloneContext> ctx) const override;
    unique_ptr<Obj, UnreleasedObj> shallowClone() const override;

    void write(std::ostream& out, roxal::ptr<SerializationContext> ctx = nullptr) const override;
    void read(std::istream& in, roxal::ptr<SerializationContext> ctx = nullptr) override;

    void trace(ValueVisitor& visitor) const override { (void)visitor; }

private:
    ptr<Eigen::Quaterniond> quat_;
    void ensureUnique() {
        if (quat_.use_count() > 1)
            quat_ = make_ptr<Eigen::Quaterniond>(*quat_);
    }
};

inline bool isOrient(const Value& v) { return isObjType(v, ObjType::Orient); }
inline ObjOrient* asOrient(const Value& v) { return static_cast<ObjOrient*>(v.asObj()); }

unique_ptr<ObjOrient, UnreleasedObj> newOrientObj();
unique_ptr<ObjOrient, UnreleasedObj> newOrientObj(const Eigen::Quaterniond& q);

std::string objOrientToString(const ObjOrient* oo);


//
// tensor

enum class TensorDType : uint8_t {
    Float16 = 0,
    Float32 = 1,
    Float64 = 2,   // default, matches double storage
    Int8    = 3,
    Int16   = 4,
    Int32   = 5,
    Int64   = 6,
    UInt8   = 7,
    UInt16  = 8,
    Bool    = 9
};

std::string to_string(TensorDType dtype);
TensorDType tensorDTypeFromString(const std::string& s);

/// Invoke `f.template operator()<T>()` with T = the C storage type of `dtype`,
/// so bulk operations can dispatch the dtype ONCE and run a tight typed loop
/// (auto-vectorizable) instead of switching per element in at()/setAt().
/// Returns false — without calling f — for dtypes with no directly computable
/// storage type (Float16, Bool); callers fall back to the generic path.
template <typename F>
inline bool withTensorDType(TensorDType dtype, F&& f)
{
    switch (dtype) {
        case TensorDType::Float32: f.template operator()<float>();    return true;
        case TensorDType::Float64: f.template operator()<double>();   return true;
        case TensorDType::Int8:    f.template operator()<int8_t>();   return true;
        case TensorDType::Int16:   f.template operator()<int16_t>();  return true;
        case TensorDType::Int32:   f.template operator()<int32_t>();  return true;
        case TensorDType::Int64:   f.template operator()<int64_t>();  return true;
        case TensorDType::UInt8:   f.template operator()<uint8_t>();  return true;
        case TensorDType::UInt16:  f.template operator()<uint16_t>(); return true;
        default: return false;
    }
}

struct ObjTensor : public Obj
{
    ObjTensor();
    ObjTensor(const std::vector<int64_t>& shape, TensorDType dtype = TensorDType::Float64);
    /// Construct by reinterpreting a raw byte buffer as the given dtype/shape.
    /// Non-ORT builds adopt the buffer (zero-copy move); ORT builds do one memcpy.
    /// bytes.size() must equal numel(shape) * dtypeSize(dtype). Host byte order.
    ObjTensor(const std::vector<int64_t>& shape, TensorDType dtype, std::vector<uint8_t>&& bytes);
    virtual ~ObjTensor();

#ifdef ROXAL_ENABLE_ONNX
    /// Construct from an ONNX Runtime value (takes ownership, zero-copy).
    /// Shape and dtype are read from the Ort::Value.
    explicit ObjTensor(Ort::Value&& ortValue);

    /// Construct over host memory allocated elsewhere, without copying:
    /// `owner` keeps `data` alive and is released with the tensor's storage.
    /// `data` must hold numel(shape) * dtypeSize(dtype) bytes.
    ObjTensor(const std::vector<int64_t>& shape, TensorDType dtype,
              std::shared_ptr<void> owner, void* data);

    /// True when the tensor data lives inside an Ort::Value.
    bool isOrtBacked() const { return ort_value_ != nullptr; }

    /// Return a const reference to the underlying Ort::Value.
    /// Throws if not ORT-backed.
    const Ort::Value& ortValue() const;

    /// Return a mutable Ort::Value (e.g. for pre-allocated inference output).
    /// Triggers COW if shared.
    Ort::Value& ortValueMut();

    /// True when the underlying Ort::Value resides in GPU memory.
    bool isOnGpu() const;

    /// If the tensor is on GPU, copy data to CPU (lazy materialization).
    /// Logically const — tensor value unchanged, only memory location.
    void ensureCpu() const;

    /// The tensor's host bytes, kept alive and unchanged while the handle is
    /// held -- a write to the tensor meanwhile copies first (COW) -- so
    /// another thread may read them without holding the tensor.  A
    /// GPU-resident tensor moves to the host first.
    std::shared_ptr<const void> sharedData() const;
#else
    bool isOrtBacked() const { return false; }
#endif

    // Shape and dtype accessors
    const std::vector<int64_t>& shape() const { return shape_; }
    int64_t rank() const { return static_cast<int64_t>(shape_.size()); }
    int64_t numel() const;  // total number of elements
    TensorDType dtype() const { return dtype_; }

    // Element access (multi-dimensional indexing). The span forms read the
    // indices in place — e.g. straight off the VM value stack — so a scalar
    // t[y, x, c] access allocates nothing; the vector forms delegate.
    Value index(const Value* indices, size_t count) const;
    Value index(const std::vector<Value>& indices) const {
        return index(indices.data(), indices.size());
    }
    void setIndex(const Value* indices, size_t count, const Value& v);
    void setIndex(const std::vector<Value>& indices, const Value& v) {
        setIndex(indices.data(), indices.size(), v);
    }

    // Single flat index access - works with both native and ORT storage.
    // Reads from ORT buffer directly without copying when ORT-backed.
    double at(int64_t flatIdx) const;
    void setAt(int64_t flatIdx, double v);

    // Reshape (returns new tensor)
    Value reshape(const std::vector<int64_t>& newShape) const;

    // Raw data pointer access (COW).
    // For ORT-backed tensors this returns the ORT buffer directly
    // (only valid when dtype is Float64; use at() for type-safe access).
    const double* data() const;
    double* dataMut();

    // Type-erased raw data access for bulk I/O (e.g., image read/write).
    // Works with any dtype. For ORT-backed tensors returns ORT buffer directly.
    const void* rawData() const;
    void* rawDataMut();  // triggers COW

    bool equals(const ObjTensor* other, double eps = 1e-15) const;
    void set(const ObjTensor* other);

    /// True when this tensor's storage is not COW-shared with any other
    /// tensor (mutating in place cannot be observed through another handle).
    bool bufferUnique() const {
#ifdef ROXAL_ENABLE_ONNX
        return ort_value_ && ort_value_.use_count() == 1 && !isOnGpu();
#else
        return data_ && data_.use_count() == 1;
#endif
    }

    unique_ptr<Obj, UnreleasedObj> clone(roxal::ptr<CloneContext> ctx) const override;
    unique_ptr<Obj, UnreleasedObj> shallowClone() const override;

    void write(std::ostream& out, roxal::ptr<SerializationContext> ctx = nullptr) const override;
    void read(std::istream& in, roxal::ptr<SerializationContext> ctx = nullptr) override;

    void trace(ValueVisitor& visitor) const override { (void)visitor; }  // no Value refs

private:
    std::vector<int64_t> shape_;
    std::vector<int64_t> strides_;
    TensorDType dtype_ = TensorDType::Float64;

#ifdef ROXAL_ENABLE_ONNX
    // ORT-backed storage.  Wrapped in shared_ptr for COW (Ort::Value is move-only).
    // When non-null, this is the authoritative data source.
    // Mutable so ensureCpu() can lazily materialize a CPU copy while remaining
    // logically const (the tensor value is unchanged).
    mutable std::shared_ptr<Ort::Value> ort_value_;

    /// COW guard for the Ort::Value (deep-copies if shared).
    void ensureOrtUnique();
#else
    // Native storage (used when ONNX Runtime is not available). Raw bytes in the
    // tensor's dtype-native layout (numel * dtypeSize bytes), matching the ORT
    // build's element type so conversions behave identically with or without ORT.
    ptr<std::vector<uint8_t>> data_;

    void ensureUnique() {
        if (data_.use_count() > 1)
            data_ = make_ptr<std::vector<uint8_t>>(*data_);
    }
#endif

    void computeStrides();
    int64_t flatIndex(const std::vector<int64_t>& indices) const;

    // Expand a mixed integer/range index list into per-dimension index lists.
    // Integer indices contribute a single-element list and are squeezed out of
    // sliceShape; ranges contribute their in-bounds expansion and one
    // sliceShape dimension. Shared by index() and setIndex() so read-slice and
    // write-slice semantics cannot drift.
    void collectSliceIndices(const Value* indices, size_t count,
                             std::vector<std::vector<int64_t>>& dimIndices,
                             std::vector<int64_t>& sliceShape) const;
};

inline bool isTensor(const Value& v) { return isObjType(v, ObjType::Tensor); }
inline ObjTensor* asTensor(const Value& v) { return static_cast<ObjTensor*>(v.asObj()); }

/// @brief Clone values with value semantics that require explicit cloning.
/// @param v The value to potentially clone.
/// @return A cloned value if v is an object with value semantics (vector/matrix/tensor),
///         otherwise returns v unchanged. Primitives and immutable objects (strings) don't need cloning.
/// @note Clone is cheap for vector/matrix/tensor due to copy-on-write (COW) -
///       data is shared until mutation, when it's copied lazily.
inline Value cloneIfValueSemantics(const Value& v) {
    // Only clone mutable objects that should have value semantics
    // Primitives are copied by value naturally, ObjPrimitive (strings) are immutable
    // Note: clone() uses COW for vector/matrix/tensor - data is shared, not copied
    // nullptr context is fine here - value semantics types (vector/matrix/tensor) don't need cycle tracking
    // Const (frozen) values pass through unchanged: immutability makes the
    // reference itself safe to share, and cloning here would silently drop the
    // const bit (thawing e.g. a `var x: const tensor` at every assignment).
    if (v.isConst())
        return v;
    if (v.isObj() && v.valueSemantics() && !isObjPrimitive(v)) {
        return Value(v.asObj()->clone(nullptr));
    }
    return v;
}

unique_ptr<ObjTensor, UnreleasedObj> newTensorObj();
unique_ptr<ObjTensor, UnreleasedObj> newTensorObj(const std::vector<int64_t>& shape,
                                                   TensorDType dtype = TensorDType::Float64);
unique_ptr<ObjTensor, UnreleasedObj> newTensorObj(const std::vector<int64_t>& shape,
                                                   const std::vector<double>& data,
                                                   TensorDType dtype = TensorDType::Float64);
/// Create a tensor by reinterpreting a raw byte buffer as the given dtype/shape.
/// `len` must equal numel(shape) * dtypeSize(dtype). Host byte order. Copies.
unique_ptr<ObjTensor, UnreleasedObj> newTensorObj(const std::vector<int64_t>& shape,
                                                   TensorDType dtype,
                                                   const uint8_t* bytes, size_t len);
/// Same, adopting the buffer (non-ORT: zero-copy move; ORT: one memcpy).
unique_ptr<ObjTensor, UnreleasedObj> newTensorObj(const std::vector<int64_t>& shape,
                                                   TensorDType dtype,
                                                   std::vector<uint8_t>&& bytes);
/// Byte size of one element of the given dtype (available in both builds).
size_t tensorDTypeSize(TensorDType dtype);

/// Read/write element `idx` of a dtype-native buffer (as returned by
/// ObjTensor::rawData()/rawDataMut(), in either build) as a double.  For bulk
/// loops: take the raw pointer once and use these, rather than per-element
/// ObjTensor::at()/setAt(), which pay the COW/MVCC/write-epoch bookkeeping of
/// a mutation on every call.
double tensorRawElementAsDouble(const void* base, TensorDType dtype, int64_t idx);
void tensorRawSetElementFromDouble(void* base, TensorDType dtype, int64_t idx, double v);

#ifdef ROXAL_ENABLE_ONNX
/// Create a tensor that takes ownership of an Ort::Value (zero-copy).
unique_ptr<ObjTensor, UnreleasedObj> newTensorObj(Ort::Value&& ortValue);
/// Create a tensor over host memory allocated elsewhere (zero-copy); `owner`
/// keeps `data` alive.
unique_ptr<ObjTensor, UnreleasedObj> newTensorObj(const std::vector<int64_t>& shape,
                                                   TensorDType dtype,
                                                   std::shared_ptr<void> owner, void* data);
#endif

std::string objTensorToString(const ObjTensor* ot);


//
// signal (dataflow signal wrapper)

struct ObjSignal : public Obj {
    ObjSignal(ptr<df::Signal> s, bool borrowed = false);
    virtual ~ObjSignal();
    ObjEventType* ensureChangeEventType();
    ptr<df::Signal> signal;
    df::DataflowEngine* engine;

    // Borrowed (non-owning) wrapper: does not take part in the wrapper
    // refcount, so dropping it can never trigger removeSignal / pipeline
    // teardown.  Used by introspection (inspect module), which must be able
    // to hand out signals — including previously-unwrapped internal ones —
    // without becoming responsible for their lifecycle.
    bool borrowed = false;
    // Lazily initialized `SignalChanged` event type shared by all emissions.
    Value changeEventType;
    weak_ptr<df::Signal> changeEventSignal;
    // Registration of the emitter on changeEventSignal.  Held so re-targeting to a
    // different signal cancels the old one -- otherwise the previous signal keeps
    // emitting into this same (still-live) event type.
    Subscription changeEventSub;
    bool changeEventUsesTimeSpan = false;

    unique_ptr<Obj, UnreleasedObj> clone(roxal::ptr<CloneContext> ctx) const override;

    void write(std::ostream& out, roxal::ptr<SerializationContext> ctx = nullptr) const override;
    void read(std::istream& in, roxal::ptr<SerializationContext> ctx = nullptr) override;

    void trace(ValueVisitor& visitor) const override;
    void dropReferences() override;
};

inline bool isSignal(const Value& v) { return isObjType(v, ObjType::Signal); }
inline ObjSignal* asSignal(const Value& v) { return static_cast<ObjSignal*>(v.asObj()); }

unique_ptr<ObjSignal, UnreleasedObj> newSignalObj(ptr<df::Signal> s, bool borrowed = false);
std::string objSignalToString(const ObjSignal* os);

// Write a signal's value from a script (`sig.set(v)`, `sig <- v`): refused,
// with the signal's name, when the signal is not an undriven source or the
// caller is inside a dataflow node body.
void setSignalChecked(ObjSignal* sig, const Value& v);


// A lightweight property-change observer that a MonitoredValue slot can hold INSTEAD
// of a full dataflow ObjSignal, so C++ can be notified of a property change without
// creating/registering a df::Signal. Holds a shared ChangeNotifier (C++ callbacks).
// Internal: never exposed to Roxal code, only lives in property slots; the callbacks
// are C++ functions (no Roxal Values), so trace() is empty and it isn't serialized.
struct ObjChangeNotifier : public Obj {
    ObjChangeNotifier() { type = ObjType::ChangeNotifier; }
    virtual ~ObjChangeNotifier() {}

    ChangeNotifier notifier;

    void trace(ValueVisitor& visitor) const override { (void)visitor; }
    void dropReferences() override { notifier.clear(); }
    unique_ptr<Obj, UnreleasedObj> clone(roxal::ptr<CloneContext> ctx) const override;
    void write(std::ostream& out, roxal::ptr<SerializationContext> ctx = nullptr) const override;
    void read(std::istream& in, roxal::ptr<SerializationContext> ctx = nullptr) override;
};

inline bool isChangeNotifier(const Value& v) { return isObjType(v, ObjType::ChangeNotifier); }
inline ObjChangeNotifier* asChangeNotifier(const Value& v) { return static_cast<ObjChangeNotifier*>(v.asObj()); }

unique_ptr<ObjChangeNotifier, UnreleasedObj> newChangeNotifierObj();


//
// event types and instances

struct ObjEventType : public Obj {
    struct PayloadProperty {
        ustring name;
        Value type;
        Value initialValue;
    };

    struct PayloadPropertyView {
        size_t index;
        const PayloadProperty* property;
        uint16_t hash15;
    };

    explicit ObjEventType(const ustring& name);
    virtual ~ObjEventType() {}

    ustring name;
    Value superType;
    std::vector<PayloadProperty> payloadProperties;
    std::unordered_map<int32_t, size_t> propertyLookup;

    // How many leading payloadProperties entries came from the super type the
    // last time extendEventType() ran.  Lets a re-run (the compiler re-emits
    // EventExtend once a forward-declared super event's body has completed)
    // tell an inherited copy from a field this event declared itself, so a
    // genuine duplicate is still reported.  Transient per module execution;
    // not serialized.
    size_t inheritedPayloadCount { 0 };

    // list of subscribed handler closures (weak references).  Shared across
    // threads: an emitter (any thread) scans it while handler threads
    // subscribe and unsubscribe, so every access goes through the lock --
    // scan a get() snapshot, prune with erase_if.
    atomic_vector<Value> subscribers;

    std::vector<PayloadPropertyView> orderedPayloadProperties() const;
    std::optional<PayloadPropertyView> findPayloadPropertyByHash15(uint16_t hash15,
                                                                   bool& ambiguous) const;

    unique_ptr<Obj, UnreleasedObj> clone(roxal::ptr<CloneContext> ctx) const override;

    void write(std::ostream& out, roxal::ptr<SerializationContext> ctx = nullptr) const override;
    void read(std::istream& in, roxal::ptr<SerializationContext> ctx = nullptr) override;

    void trace(ValueVisitor& visitor) const override;
    void dropReferences() override;
};

struct ObjEventInstance : public Obj {
    explicit ObjEventInstance(const Value& eventType);
    virtual ~ObjEventInstance() {}

    Value typeHandle;
    std::unordered_map<int32_t, Value> payload;  // keyed by property name hash

    unique_ptr<Obj, UnreleasedObj> clone(roxal::ptr<CloneContext> ctx) const override;

    void write(std::ostream& out, roxal::ptr<SerializationContext> ctx = nullptr) const override;
    void read(std::istream& in, roxal::ptr<SerializationContext> ctx = nullptr) override;

    void trace(ValueVisitor& visitor) const override;
    void dropReferences() override;
};

inline bool isEventType(const Value& v) { return isObjType(v, ObjType::EventType); }
inline ObjEventType* asEventType(const Value& v) { return static_cast<ObjEventType*>(v.asObj()); }

inline bool isEventInstance(const Value& v) { return isObjType(v, ObjType::EventInstance); }
inline ObjEventInstance* asEventInstance(const Value& v) { return static_cast<ObjEventInstance*>(v.asObj()); }

unique_ptr<ObjEventType, UnreleasedObj> newEventTypeObj(const ustring& name,
                                                         Value superType = Value::nilVal());
unique_ptr<ObjEventInstance, UnreleasedObj> newEventInstanceObj(const Value& eventType,
                                                                std::unordered_map<int32_t, Value> payload = {});
std::string objEventTypeToString(const ObjEventType* ev);
std::string objEventInstanceToString(const ObjEventInstance* ev);


//
// dynamic library handle

struct ObjLibrary : public Obj {
    ObjLibrary(void* h) : handle(h) { type = ObjType::Library; }
    virtual ~ObjLibrary();
    void* handle;

    unique_ptr<Obj, UnreleasedObj> clone(roxal::ptr<CloneContext> ctx) const override;

    void write(std::ostream& out, roxal::ptr<SerializationContext> ctx = nullptr) const override;
    void read(std::istream& in, roxal::ptr<SerializationContext> ctx = nullptr) override;

    void trace(ValueVisitor& visitor) const override { (void)visitor; }
};

inline bool isLibrary(const Value& v) { return isObjType(v, ObjType::Library); }
inline ObjLibrary* asLibrary(const Value& v) { return static_cast<ObjLibrary*>(v.asObj()); }

unique_ptr<ObjLibrary, UnreleasedObj> newLibraryObj(void* handle);
std::string objLibraryToString(const ObjLibrary* lib);

//
// opaque foreign pointer

struct ObjForeignPtr : public Obj {
    ObjForeignPtr(void* p) : ptr(p) { type = ObjType::ForeignPtr; }
    virtual ~ObjForeignPtr() { if (cleanup) cleanup(ptr); }

    void registerCleanup(std::function<void(void*)> fn) { cleanup = std::move(fn); }

    void* ptr;
    std::function<void(void*)> cleanup;

    unique_ptr<Obj, UnreleasedObj> clone(roxal::ptr<CloneContext> ctx) const override;

    void write(std::ostream& out, roxal::ptr<SerializationContext> ctx = nullptr) const override;
    void read(std::istream& in, roxal::ptr<SerializationContext> ctx = nullptr) override;

    void trace(ValueVisitor& visitor) const override { (void)visitor; }
};

inline bool isForeignPtr(const Value& v) { return isObjType(v, ObjType::ForeignPtr); }
inline ObjForeignPtr* asForeignPtr(const Value& v) { return static_cast<ObjForeignPtr*>(v.asObj()); }

unique_ptr<ObjForeignPtr, UnreleasedObj> newForeignPtrObj(void* ptr);
std::string objForeignPtrToString(const ObjForeignPtr* fp);


//
// file handle

struct ObjFile : public Obj {
    ObjFile(roxal::ptr<std::fstream> f, bool binary = false)
        : file(std::move(f)), binary(binary) { type = ObjType::File; }
    virtual ~ObjFile() {
        std::lock_guard<std::mutex> lock(mutex);
        if (file && file->is_open()) file->close();
    }
    roxal::ptr<std::fstream> file;
    bool binary;
    mutable std::mutex mutex;

    unique_ptr<Obj, UnreleasedObj> clone(roxal::ptr<CloneContext> ctx) const override;

    void write(std::ostream& out, roxal::ptr<SerializationContext> ctx = nullptr) const override;
    void read(std::istream& in, roxal::ptr<SerializationContext> ctx = nullptr) override;

    void trace(ValueVisitor& visitor) const override { (void)visitor; }
};

inline bool isFile(const Value& v) { return isObjType(v, ObjType::File); }
inline ObjFile* asFile(const Value& v) { return static_cast<ObjFile*>(v.asObj()); }

unique_ptr<ObjFile, UnreleasedObj> newFileObj(roxal::ptr<std::fstream> f, bool binary = false);
std::string objFileToString(const ObjFile* f);



//
// exception object

struct ObjException : public Obj {
    ObjException() { type = ObjType::Exception; }
    ObjException(Value msg,
                 Value exType = Value::nilVal(),
                 Value st = Value::nilVal(),
                 Value detail = Value::nilVal())
        : message(msg)
        , exType(exType)
        , stackTrace(st)
        , detail(detail)
    {
        type = ObjType::Exception;
    }
    virtual ~ObjException() {}

    Value message;
    Value exType; // object type of the exception

    Value stackTrace; // list of stack frames when raised
    Value detail;     // auxiliary data provided by native code

    unique_ptr<Obj, UnreleasedObj> clone(roxal::ptr<CloneContext> ctx) const override;

    void write(std::ostream& out, roxal::ptr<SerializationContext> ctx = nullptr) const override;
    void read(std::istream& in, roxal::ptr<SerializationContext> ctx = nullptr) override;

    void trace(ValueVisitor& visitor) const override;
    void dropReferences() override;
};

inline bool isException(const Value& v) { return isObjType(v, ObjType::Exception); }
inline ObjException* asException(const Value& v) { return static_cast<ObjException*>(v.asObj()); }

unique_ptr<ObjException, UnreleasedObj> newExceptionObj(Value message = Value::nilVal(),
                                                        Value exType = Value::nilVal(),
                                                        Value stackTrace = Value::nilVal(),
                                                        Value detail = Value::nilVal());
std::string objExceptionToString(const ObjException* ex);
std::string objExceptionStackTraceToString(const ObjException* ex);
std::string stackTraceToString(Value frames);


//
// function

enum class FunctionType {
    Function,
    Method,
    Initializer,
    Module
};

std::string toString(FunctionType ft);

struct ObjModuleType; // forward

class VM; // forward for native functions
struct ArgsView; // forward for native functions
//using NativeFn = std::function<Value(VM&, ArgsView)>;

// Info for functions declared in .rox with C++ native implementation attached via link()
struct BuiltinFuncInfo {
    NativeFn function;
    std::vector<Value> defaultValues;
    uint32_t resolveArgMask {0};  // bit N set → resolve future arg N before native call
    bool noMutateSelf {false};    // method doesn't mutate receiver state
    uint32_t noMutateArgs {0};    // bitmask: bit N set → arg N not mutated
    bool resolveReturn {false};   // if true, resolve returned future before caller resumes

    BuiltinFuncInfo() = default;
    BuiltinFuncInfo(NativeFn fn, std::vector<Value> defaults = {}, uint32_t mask = 0,
                    bool noMutateSelf_ = false, uint32_t noMutateArgs_ = 0)
        : function(fn), defaultValues(std::move(defaults)), resolveArgMask(mask),
          noMutateSelf(noMutateSelf_), noMutateArgs(noMutateArgs_) {}
};

struct ObjFunction : public Obj
{
    ObjFunction(const ustring& name,
                const ustring& packageName,
                const ustring& moduleName,
                const ustring& sourceName);
    virtual ~ObjFunction();

    ustring name;
    std::optional<ptr<roxal::type::Type>> funcType;
    int arity;
    int upvalueCount;
    ptr<Chunk> chunk;
    std::vector<ptr<ast::Annotation>> annotations;
    ustring doc;
    void* nativeSpec { nullptr }; // for ffi or other native info
    unique_ptr<BuiltinFuncInfo> builtinInfo;  // non-null when C++ impl attached via link()

    bool strict;        // true if function was compiled in strict mode

    FunctionType fnType { FunctionType::Function };
    Value ownerType { Value::nilVal() }; // weak ref owning type
    ast::Access access { ast::Access::Public };
    ast::MethodModifiers methodModifiers { 0 }; // bitset of MethodModifier flags

    // for parameters with default values that must be re-evaluated on each call
    //  this is map from param name ustring::hashCode() -> Value ObjFunction
    //  (where ObjFunction is a function that takes no params and returns the default value)
    std::map<int32_t, Value> paramDefaultFunc;

    Value moduleType; // ObjModuleType

    void clear(); // reset to blank without other reference values

    unique_ptr<Obj, UnreleasedObj> clone(roxal::ptr<CloneContext> ctx) const override;

    void write(std::ostream& out, roxal::ptr<SerializationContext> ctx = nullptr) const override;
    void read(std::istream& in, roxal::ptr<SerializationContext> ctx = nullptr) override;

    void trace(ValueVisitor& visitor) const override;
    void dropReferences() override;
};

inline bool isFunction(const Value& v) { return isObjType(v, ObjType::Function); }
inline ObjFunction* asFunction(const Value& v) {
    debug_assert_msg(isFunction(v), "Value is an ObjFunction");
    return static_cast<ObjFunction*>(v.asObj());
}


inline unique_ptr<ObjFunction, UnreleasedObj> newFunctionObj(const ustring& name,
                                   const ustring& packageName,
                                   const ustring& moduleName,
                                   const ustring& sourceName) {
    #ifdef DEBUG_BUILD
    return newObj<ObjFunction>(toUTF8StdString(name), __FILE__, __LINE__, name, packageName, moduleName, sourceName);
    #else
    return newObj<ObjFunction>(name, packageName, moduleName, sourceName);
    #endif
}

std::string objFunctionToString(const ObjFunction* of);


//
// Upvalue

struct ObjUpvalue : public Obj {
    ObjUpvalue(Value* v)
    {
        type = ObjType::Upvalue;
        location = v;
    }
    virtual ~ObjUpvalue() {}

    Value* location;
    Value closed;

    unique_ptr<Obj, UnreleasedObj> clone(roxal::ptr<CloneContext> ctx) const override;

    void write(std::ostream& out, roxal::ptr<SerializationContext> ctx = nullptr) const override;
    void read(std::istream& in, roxal::ptr<SerializationContext> ctx = nullptr) override;

    void trace(ValueVisitor& visitor) const override;
    void dropReferences() override;
};

inline bool isUpvalue(const Value& v) { return isObjType(v, ObjType::Upvalue); }
inline ObjUpvalue* asUpvalue(const Value& v) { return static_cast<ObjUpvalue*>(v.asObj()); }

inline unique_ptr<ObjUpvalue, UnreleasedObj> newUpvalueObj(Value* v) {
    #ifdef DEBUG_BUILD
    return newObj<ObjUpvalue>(__func__,__FILE__,__LINE__,v);
    #else
    return newObj<ObjUpvalue>(v);
    #endif
}


//
// Closure

struct ObjClosure : public Obj
{
    ObjClosure(const Value& f = Value::nilVal()) : function(f) {
        type = ObjType::Closure;
        if (function.isNonNil()) {
            debug_assert_msg(isFunction(function), "Value is an ObjFunction");
            upvalues.resize(asFunction(function)->upvalueCount);
        }
    }
    virtual ~ObjClosure() {
        upvalues.clear();
    }

    Value function; // ObjFunction
    std::vector<Value> upvalues; // ObjUpvalue

    // thread expected to execute this closure when used as an event handler
    weak_ptr<Thread> handlerThread;

    unique_ptr<Obj, UnreleasedObj> clone(roxal::ptr<CloneContext> ctx) const override;

    void write(std::ostream& out, roxal::ptr<SerializationContext> ctx = nullptr) const override;
    void read(std::istream& in, roxal::ptr<SerializationContext> ctx = nullptr) override;

    void trace(ValueVisitor& visitor) const override;
    void dropReferences() override;
};

inline bool isClosure(const Value& v) { return isObjType(v, ObjType::Closure); }
inline ObjClosure* asClosure(const Value& v) {
    debug_assert_msg(isClosure(v), "Value is an ObjClosure");
    return static_cast<ObjClosure*>(v.asObj());
}

inline unique_ptr<ObjClosure, UnreleasedObj> newClosureObj(Value function) { // ObjFunction
    debug_assert_msg(isFunction(function), "Value is an ObjFunction");
    #ifdef DEBUG_BUILD
    return newObj<ObjClosure>(toUTF8StdString(asFunction(function)->name),__FILE__,__LINE__,function);
    #else
    return newObj<ObjClosure>(function);
    #endif
}



// future

struct ObjCombinator; // forward

// Something else to tell when a future resolves -- a dataflow engine polling
// the async bodies of its nodes.  Held weakly; told on the resolving thread,
// so it must be quick and must not block.
struct FutureWakeTarget {
    virtual ~FutureWakeTarget() = default;
    virtual void futureResolved() = 0;
};

// Waiter on an ObjFuture. A Thread (woken via Thread::wake()), a Combinator
// slot (woken via ObjCombinator::notifySlotReady()), or a FutureWakeTarget.
// The combinator entry holds a weak Value reference to avoid keeping the
// combinator alive past its useful lifetime.
struct ObjFutureWaiter {
    enum class Kind { Thread, Combinator, Target };
    Kind kind { Kind::Thread };
    weak_ptr<Thread> thread;
    Value combinator { Value::nilVal() };  // weak ref to ObjCombinator
    uint32_t slotIndex { 0 };
    std::weak_ptr<FutureWakeTarget> target;
};

// The waiters of one future, in a block of their own: whatever resolves the
// future wakes them through it, without holding the ObjFuture (see
// NativePromise).  Emptied when the ObjFuture goes, so a combinator's weak
// reference never outlives it here.
struct FutureWaitList {
    std::mutex mutex;
    std::vector<ObjFutureWaiter> waiters;

    void addThread(const ptr<Thread>& t);
    void addCombinator(const Value& cbWeak, uint32_t slotIndex);
    void addTarget(const std::shared_ptr<FutureWakeTarget>& target);

    // The future resolved to `resolved`: wake its threads, notify its
    // combinators and targets, once.  A combinator's result is allocated
    // here, so the calling thread must be one the GC can see.
    void wake(const Value& resolved);

    void clear();
};

struct ObjFuture : public Obj
{
    ObjFuture(const std::shared_future<Value>& fv,
              ptr<type::Type> promisedType = nullptr,
              std::shared_ptr<FutureWaitList> waitList = nullptr)
        : future(fv), promisedType(std::move(promisedType)),
          waitList(waitList ? std::move(waitList) : std::make_shared<FutureWaitList>())
    {
        type = ObjType::Future;
    }
    virtual ~ObjFuture() { waitList->clear(); }

    Value asValue() { return future.valid() ? future.get() : Value::nilVal(); }

    std::shared_future<Value> future;
    ptr<type::Type> promisedType;  // type of the promised value (nullptr = unknown)

    // Strong reference to the producer object (e.g. an ObjCombinator) so the
    // producer is kept alive while the future is reachable. nilVal for plain
    // actor-method futures.
    Value producer { Value::nilVal() };

    std::shared_ptr<FutureWaitList> waitList;

    void addWaiter(const ptr<Thread>& t) { waitList->addThread(t); }
    // `cbWeak` must be a weak Value reference to an ObjCombinator.
    void addCombinatorWaiter(const Value& cbWeak, uint32_t slotIndex)
    { waitList->addCombinator(cbWeak, slotIndex); }
    // Told at once if the future has already resolved.
    void addWakeTarget(const std::shared_ptr<FutureWakeTarget>& target);
    // After resolving the future (an actor call's): wake what waits on it.
    void wakeWaiters();

    unique_ptr<Obj, UnreleasedObj> clone(roxal::ptr<CloneContext> ctx) const override;

    void write(std::ostream& out, roxal::ptr<SerializationContext> ctx = nullptr) const override;
    void read(std::istream& in, roxal::ptr<SerializationContext> ctx = nullptr) override;

    void trace(ValueVisitor& visitor) const override;
    void dropReferences() override;
};

inline bool isFuture(const Value& v) { return isObjType(v, ObjType::Future); }
inline ObjFuture* asFuture(const Value& v) {
    debug_assert_msg(isFuture(v), "Value is an ObjFuture");
    return static_cast<ObjFuture*>(v.asObj());
}

inline unique_ptr<ObjFuture, UnreleasedObj> newFutureObj(const std::shared_future<Value>& fv,
                                                         ptr<type::Type> promisedType = nullptr,
                                                         std::shared_ptr<FutureWaitList> waitList = nullptr) {
    #ifdef DEBUG_BUILD
    return newObj<ObjFuture>(__func__, __FILE__,__LINE__,fv, std::move(promisedType), std::move(waitList));
    #else
    return newObj<ObjFuture>(fv, std::move(promisedType), std::move(waitList));
    #endif
}

// The producing end of a future a native function returns, for a thread
// that is not the VM's (an inference worker, an I/O loop).  Resolving it
// fulfils the future AND wakes what waits on it -- a thread blocked on it,
// an allof()/anyof() over it, a dataflow engine polling it -- which a bare
// std::promise cannot: they wait on the ObjFuture, which such a thread does
// not hold.
class NativePromise {
public:
    NativePromise();
    NativePromise(const NativePromise&) = delete;
    NativePromise& operator=(const NativePromise&) = delete;

    // The future to hand to Roxal: made on a VM thread, once.
    Value future(ptr<type::Type> promisedType = nullptr);
    // The same future, for native code to wait on or inspect (copy it before
    // resolving: afterwards this end holds nothing).
    const std::shared_future<Value>& sharedFuture() const { return shared_; }

    // Fulfil it -- once -- on any thread, holding no lock a mutator might
    // wait for.  `value` must have been made where the GC could see it (a VM
    // thread, or inside an ExternalParticipant).  Waking the waiters may
    // allocate, so a thread the GC does not know joins it for that; and this
    // end lets go of the value before returning, so dropping it later, on any
    // thread, releases no Value.
    void resolve(const Value& value);

private:
    std::promise<Value> promise_;
    std::shared_future<Value> shared_;
    std::shared_ptr<FutureWaitList> waitList_;
};



// combinator (allof / anyof)
//
// Composes a set of futures, event types, and bool-signal values into a
// single future that resolves when all (Mode::All) or the first (Mode::Any)
// inputs resolve. Each slot is wired up at construction with a wakeup that
// calls notifySlotReady — futures via ObjFuture::waiters, event/signal
// slots via a one-shot HandlerRegistration with combinatorTarget set.
//
// The output future is kept alive (and the combinator with it) until either
// the user releases all references to the future, or the combinator is
// fulfilled and its subscriptions are released.
struct ObjCombinator : public Obj
{
    enum class Mode { All, Any };
    enum class SlotKind { Future, EventType, Signal };

    struct Slot {
        SlotKind kind { SlotKind::Future };
        Value input { Value::nilVal() };       // strong ref to ObjFuture / ObjEventType / ObjSignal
        Value resolvedValue { Value::nilVal() }; // captured for All mode list assembly
        // Strong ref to the relay closure (event/signal slots only). Held
        // so the closure stays alive while the slot is unfulfilled. Cleared
        // on cancel(); HandlerRegistration also holds a strong ref so the
        // closure survives until the registration is itself removed.
        Value relayClosure { Value::nilVal() };
        bool resolved { false };
    };

    ObjCombinator(Mode m, size_t slotCount)
      : mode(m), pendingCount(slotCount), promise(make_ptr<std::promise<Value>>())
    {
        type = ObjType::Combinator;
        slots.resize(slotCount);
    }
    virtual ~ObjCombinator() {}

    std::shared_future<Value> sharedFuture() {
        return promise->get_future().share();
    }

    // Called when slot[slotIndex] becomes ready with `value`.
    // Thread-safe; idempotent once fulfilled.
    void notifySlotReady(uint32_t slotIndex, const Value& value);

    // Unsubscribe combinator from any unfulfilled slots. Safe to call multiple
    // times; called automatically when fulfilled or when dropping references.
    void cancel();

    Mode mode;
    size_t pendingCount;
    bool fulfilled { false };
    std::vector<Slot> slots;
    ptr<std::promise<Value>> promise;
    // Weak Value reference to the output ObjFuture wrapping our promise's
    // shared_future. We wake its waiter list after set_value so a combinator
    // composed of combinators (nested) propagates correctly. Set by the
    // builtin once the output future is constructed.
    Value outputFuture { Value::nilVal() };
    mutable std::mutex mutex;

    unique_ptr<Obj, UnreleasedObj> clone(roxal::ptr<CloneContext> ctx) const override;

    void write(std::ostream& out, roxal::ptr<SerializationContext> ctx = nullptr) const override;
    void read(std::istream& in, roxal::ptr<SerializationContext> ctx = nullptr) override;

    void trace(ValueVisitor& visitor) const override;
    void dropReferences() override;
};

inline bool isCombinator(const Value& v) { return isObjType(v, ObjType::Combinator); }
inline ObjCombinator* asCombinator(const Value& v) {
    debug_assert_msg(isCombinator(v), "Value is an ObjCombinator");
    return static_cast<ObjCombinator*>(v.asObj());
}

inline unique_ptr<ObjCombinator, UnreleasedObj> newCombinatorObj(ObjCombinator::Mode mode,
                                                                  size_t slotCount) {
    #ifdef DEBUG_BUILD
    return newObj<ObjCombinator>(__func__, __FILE__,__LINE__,mode, slotCount);
    #else
    return newObj<ObjCombinator>(mode, slotCount);
    #endif
}



//
// native function

struct ObjNative : public Obj
{
    ObjNative(NativeFn function, void* data=nullptr,
              ptr<roxal::type::Type> funcType=nullptr,
              std::vector<Value> defaults = {});
    virtual ~ObjNative() {}

    NativeFn function;
    void* data;
    ptr<roxal::type::Type> funcType;
    std::vector<Value> defaultValues;
    uint32_t resolveArgMask {0}; // bit N set → resolve arg N before call

    unique_ptr<Obj, UnreleasedObj> clone(roxal::ptr<CloneContext> ctx) const override;

    void write(std::ostream& out, roxal::ptr<SerializationContext> ctx = nullptr) const override;
    void read(std::istream& in, roxal::ptr<SerializationContext> ctx = nullptr) override;

    void trace(ValueVisitor& visitor) const override;
    void dropReferences() override;
};

inline bool isNative(const Value& v) { return isObjType(v, ObjType::Native); }
inline ObjNative* asNative(const Value& v) { return static_cast<ObjNative*>(v.asObj()); }

unique_ptr<ObjNative, UnreleasedObj> newNativeObj(NativeFn function, void* data=nullptr,
                        ptr<roxal::type::Type> funcType=nullptr,
                        std::vector<Value> defaults = {});




//
// runtime type

//FIXME!!!: collision exists for Obj::type == ObjType::Type - it is used
//       both by ObjTypeSpec and by ObjPrimitive for builtin type
struct ObjTypeSpec : public Obj
{
    ObjTypeSpec() {
        type = ObjType::Type;
        typeValue = ValueType::Nil;
    }
    virtual ~ObjTypeSpec() {}

    ValueType typeValue;

    unique_ptr<Obj, UnreleasedObj> clone(roxal::ptr<CloneContext> ctx) const override;

    void write(std::ostream& out, roxal::ptr<SerializationContext> ctx = nullptr) const override;
    void read(std::istream& in, roxal::ptr<SerializationContext> ctx = nullptr) override;

    void trace(ValueVisitor& visitor) const override { (void)visitor; }
};

inline bool isTypeSpec(const Value& v) { return isObjType(v,ObjType::Type); }
inline ObjTypeSpec* asTypeSpec(const Value& v) { return static_cast<ObjTypeSpec*>(v.asObj()); }

unique_ptr<ObjTypeSpec, UnreleasedObj> newTypeSpecObj(ValueType t); // primitive

std::string objTypeSpecToString(const ObjTypeSpec* ots);


//
// object|actor|interface|enum type
// TODO: separate enum out into its own ObjTypeSpec subclass

struct ObjObjectType : public ObjTypeSpec
{
    ObjObjectType(const ustring& typeName, bool isactor = false, bool isinterface = false, bool isenumeration = false);

    virtual ~ObjObjectType()
    {
        if (isEnumeration) {
            //std::cout << "unregistering enum id " << enumTypeId << std::endl << std::flush;
            enumTypes.erase(enumTypeId);
        }
    }

    ustring name;
    bool isActor;
    bool isInterface;
    bool isEnumeration;
    Value superType { Value::nilVal() }; // parent type

    // `implements` clauses on this type. Each entry is an objRef to an
    // ObjObjectType with isInterface=true. Does NOT include interfaces
    // inherited transitively via superType — those are reached by walking
    // the chain in isSubtypeOf.
    std::vector<Value> implementedInterfaces;

    bool isCStruct { false };
    int cstructArch { hostArch };
    uint16_t enumTypeId;

    // name -> type, initial value
    struct Property {
        ustring name;
        Value type;
        Value initialValue;
        ast::Access access { ast::Access::Public };
        bool isConst { false };
        Value ownerType { Value::nilVal() }; // weak ref to owning type
        std::optional<ustring> ctype;
        // Resolved element type for a `SomeCStruct[N]` ctype. A Roxal list carries no
        // element type (unlike a C array), and the ctype is only text, so the base name
        // is resolved against the declaring module's namespace at declaration time --
        // the FFI marshals during a call, where that namespace is out of reach.
        // Nil for scalar arrays and every non-array member.
        Value ctypeElemType { Value::nilVal() };
    };
    std::unordered_map<int32_t, Property> properties;
    std::vector<int32_t> propertyOrder;

    struct PublicPropertyView {
        int32_t key;
        const Property* property;
        uint16_t hash15;
    };

    std::vector<PublicPropertyView> orderedPublicProperties() const;
    std::optional<PublicPropertyView> findPublicPropertyByHash15(uint16_t hash15,
                                                                 bool& ambiguous) const;

    struct Method {
        ustring name;
        Value closure;
        ast::Access access { ast::Access::Public };
        ast::MethodModifiers methodModifiers { 0 };
        Value ownerType { Value::nilVal() }; // weak ref to owning type
    };
    // Methods on a type are stored as overload sets, keyed by name hash.
    // A name with one declaration has overloads.size() == 1 — the common case;
    // call sites that don't care about overloading use the findUniqueMethod
    // helper to retrieve the single member.
    struct MethodOverloadSet {
        std::vector<Method> overloads;
    };
    std::unordered_map<int32_t, MethodOverloadSet> methods;

    // Returns the single overload for `hash` if exactly one exists, else nullptr.
    // Use this at call sites that pre-date overloading and never had to handle
    // multiple methods of the same name (getters/setters, statement-action,
    // operator dispatch, remote-actor lookup, builtin modules).
    Method* findUniqueMethod(int32_t hash) {
        auto it = methods.find(hash);
        if (it == methods.end() || it->second.overloads.size() != 1) return nullptr;
        return &it->second.overloads[0];
    }
    const Method* findUniqueMethod(int32_t hash) const {
        auto it = methods.find(hash);
        if (it == methods.end() || it->second.overloads.size() != 1) return nullptr;
        return &it->second.overloads[0];
    }

    // Returns the first overload for `hash`, or nullptr if no method has that
    // name. For sites that walk an inheritance chain looking for "is this
    // method declared on this type at all?" (e.g. init lookup) — true overload
    // resolution among the set happens at the call site separately.
    Method* firstOverload(int32_t hash) {
        auto it = methods.find(hash);
        if (it == methods.end() || it->second.overloads.empty()) return nullptr;
        return &it->second.overloads[0];
    }
    const Method* firstOverload(int32_t hash) const {
        auto it = methods.find(hash);
        if (it == methods.end() || it->second.overloads.empty()) return nullptr;
        return &it->second.overloads[0];
    }

    // Cached method-name hash of the @statement-action method on this type
    // (or the inherited one). Set during method registration; -1 means none.
    // Avoids a scan over methods on the StmtAction opcode hot path.
    int32_t statementActionMethodHash { -1 };

    // name -> value
    std::unordered_map<int32_t, std::pair<ustring, Value>> enumLabelValues;

    // nested type declarations
    struct NestedType {
        ustring name;
        Value type;
        ast::Access access { ast::Access::Public };
    };
    std::unordered_map<int32_t, NestedType> nestedTypes;

    // global enum type id -> ObjObjectType
    //  TODO: make thread safe?
    static std::unordered_map<uint16_t, ObjObjectType*> enumTypes;

    unique_ptr<Obj, UnreleasedObj> clone(roxal::ptr<CloneContext> ctx) const override;

    void write(std::ostream& out, roxal::ptr<SerializationContext> ctx = nullptr) const override;
    void read(std::istream& in, roxal::ptr<SerializationContext> ctx = nullptr) override;

    void trace(ValueVisitor& visitor) const override;
    void dropReferences() override;
};


inline bool isObjectType(const Value& v) { return isObjType(v, ObjType::Type) && ((asTypeSpec(v)->typeValue == ValueType::Object) || (asTypeSpec(v)->typeValue == ValueType::Actor)); }
inline ObjObjectType* asObjectType(const Value& v) { return static_cast<ObjObjectType*>(v.asObj()); }

// Check if sourceType is the same type as targetType or a subtype (extends/implements).
// Used by Value::is() and future promised-type assignability checks.
inline bool isSubtypeOf(ObjObjectType* sourceType, ObjObjectType* targetType) {
    ObjObjectType* t = sourceType;
    while (t) {
        if (t == targetType) return true;
        // implements: each interface in the list, plus its own extends chain
        for (const Value& ifaceVal : t->implementedInterfaces) {
            if (!isObjectType(ifaceVal)) continue;
            for (ObjObjectType* it = asObjectType(ifaceVal); it; ) {
                if (it == targetType) return true;
                if (it->superType.isNil()) break;
                it = asObjectType(it->superType);
            }
        }
        if (t->superType.isNil()) break;
        t = asObjectType(t->superType);
    }
    return false;
}

inline bool isEnumType(const Value& v) { return isObjType(v, ObjType::Type) && asTypeSpec(v)->typeValue == ValueType::Enum; }

unique_ptr<ObjObjectType, UnreleasedObj> newObjectTypeObj(const ustring& typeName, bool isActor, bool isInterface = false, bool isEnumeration = false);


struct ObjPackageType : public ObjTypeSpec
{
    // TODO

    unique_ptr<Obj, UnreleasedObj> clone(roxal::ptr<CloneContext> ctx) const override;

    void write(std::ostream& out, roxal::ptr<SerializationContext> ctx = nullptr) const override;
    void read(std::istream& in, roxal::ptr<SerializationContext> ctx = nullptr) override;

    void trace(ValueVisitor& visitor) const override { (void)visitor; }
};

// What a module is, which decides how it is linked: how an importer's .roc
// refers to it and what an import of it does at runtime.
enum class ModuleKind : uint8_t {
    Script,     // a top-level program (a file, the REPL, a submitted string)
    User,       // a .rox module resolved through the module search path
    Builtin,    // a native module (ModuleSys, ModuleNN, ...), with or without a companion .rox
    Package,    // a namespace node created for the package components of a dotted import
    Idl,        // a module generated from a .idl file (dds)
    Proto,      // a module generated from a .proto file (grpc)
};

// Identity of a source file at one moment: a .roc records the stamp of its own
// source and of every source it was compiled against, and is valid only while
// every stamp still matches EXACTLY.  (A newer-cache-than-source rule misses a
// source replaced by an older copy: rsync -a, cp -p, archive extraction.)
struct SourceStamp {
    int64_t mtimeNs { 0 };
    uint64_t size { 0 };

    bool isSet() const { return mtimeNs != 0 || size != 0; }
    bool operator==(const SourceStamp& other) const {
        return mtimeNs == other.mtimeNs && size == other.size;
    }
    bool operator!=(const SourceStamp& other) const { return !(*this == other); }

    // The file's current stamp; unset if it cannot be stat'ed.
    static SourceStamp of(const std::string& path);
};

// One module this module was compiled against.  Recorded in its .roc so a
// load can re-resolve the module by name, re-validate it by stamp, and
// re-import an .idl/.proto file with the same annotations.
struct ModuleDep {
    ModuleKind kind { ModuleKind::User };
    ustring qualifiedName;                  // dotted module name (or the builtin registry key)
    std::string resolvedPath;               // canonical source path; empty for a builtin
    SourceStamp stamp;                      // of resolvedPath, at compile time
    std::vector<std::string> annotations;   // import-statement annotation names (.idl/.proto)
    bool direct { true };                   // false: reached only through another dependency
    // The dependency's module, for the cache writer's link table (traced by
    // ObjModuleType::trace and the compiler's ModuleScope); the objects are
    // pinned by the VM anyway (allModules / the registry).
    Value module { Value::nilVal() };
};

// One import statement's binding into this module: `import a.b.c` binds `a`
// here, `b` under the `a` package node and the module `c` under `b`.
struct ImportBinding {
    std::vector<ustring> components;
    uint32_t depIndex { 0 };                // into ModuleLinkInfo::deps
};

// Everything a .roc needs to link this module back into a VM, kept on the
// module so it is there whether the module was compiled or loaded from cache.
// Holds Values only through ModuleDep::module (see traceValues).
struct ModuleLinkInfo {
    SourceStamp stamp;                      // this module's own source
    std::vector<ModuleDep> deps;
    std::vector<ImportBinding> bindings;

    template<typename Visitor>
    void traceValues(Visitor& visitor) const {
        for (const auto& dep : deps)
            visitor.visit(dep.module);
    }
};

struct ObjModuleType : public ObjTypeSpec
{
    ObjModuleType(const ustring& typeName);

    virtual ~ObjModuleType();

    ustring name;
    ustring fullName;
    ustring sourcePath;
    ModuleKind kind { ModuleKind::Script };

    ModuleLinkInfo linkInfo;

    // The module's compiled main function (a user module's body), run once per
    // VM by the first import of it to execute.  Set by the compiler's
    // ensureUserModule; nil for a module that has no body of its own (builtin,
    // package, .idl/.proto) and for a top-level script.
    Value initFunction { Value::nilVal() };
    enum class InitState : uint8_t { NotStarted, Running, Done };
    std::atomic<InitState> initState { InitState::NotStarted };
    std::atomic<uint64_t> initOwner { 0 };  // thread id running the body while Running

    // variables declared at runtime via VM OpCode::DefineModuleVar
    VariablesMap vars;
    std::unordered_set<int32_t> constVars;
    // Names in `vars` an import bound (a module name, `import m.*` / named
    // symbols, a host launch's standard imports) rather than the module's own
    // declarations -- the debugger lists the two apart.  A declaration of the
    // same name makes it the module's own again.  Name hashes, like constVars.
    std::unordered_set<int32_t> importedVars;

    void registerModuleAlias(const ustring& alias,
                             const ustring& moduleFullName);
    std::vector<std::pair<ustring, ustring>> moduleAliasSnapshot() const;
    ustring moduleAliasFullName(const ustring& alias) const;
    void clearModuleAliases();

    // Registered literal suffixes: suffix string -> function name
    // Populated during compilation of @suffix-annotated functions.
    std::unordered_map<ustring, ustring> registeredSuffixes;

    // cstruct type annotations: type name hash -> arch (32 or 64)
    std::unordered_map<int32_t, int> cstructArch;
    // property ctype annotations: type name hash -> (prop name hash -> ctype)
    std::unordered_map<int32_t, std::unordered_map<int32_t, ustring>> propertyCTypes;

    // Annotations attached to this module's top-level declarations (var, const
    // and type), by declaration name hash -- the declaration counterpart of
    // ObjFunction::annotations, which already retains them for callables.
    // Retained in the same shape: the nodes are data records reconstructed by
    // readAnnotation(), not a live parse tree, so they survive the bytecode
    // cache and a host or tool never has to re-parse the source to see them.
    // Kept here rather than on VariablesMap::MonitoredValue because that slot
    // is the hot MVCC/signal cell shared with ObjectInstance::PropertyMap,
    // while this is cold, per-declaration data.  A declaring destructure
    // records the same list under each target name.
    // ptr<ast::Annotation> is a shared_ptr, not a GC object and not a Value, so
    // (unlike the CLAUDE.md rule for Value members) this needs no tracing in
    // ObjModuleType::trace() / SimpleMarkSweepGC.cpp.
    std::unordered_map<int32_t, std::vector<ptr<ast::Annotation>>> declAnnotations;

    // Compile-time member metadata for the types this module declares, so a
    // module importing this one can resolve bare inherited names inside a
    // subtype of one of them.  The compiler's own per-module registry does not
    // outlive the import's compilation, and a cached module never recompiles,
    // so the information has to travel with the module.  Declaration order is
    // preserved (positional `init` and dict(obj) depend on it).  MemberInfo
    // holds no Value, so this needs no tracing in ObjModuleType::trace().
    // type name -> its members in declaration order
    std::unordered_map<ustring,
                       std::vector<std::pair<ustring, type::MemberInfo>>> typeMembers;

    static atomic_vector<Value> allModules;

    unique_ptr<Obj, UnreleasedObj> clone(roxal::ptr<CloneContext> ctx) const override;

    void write(std::ostream& out, roxal::ptr<SerializationContext> ctx = nullptr) const override;
    void read(std::istream& in, roxal::ptr<SerializationContext> ctx = nullptr) override;

    // The compile-time metadata (cstructArch, propertyCTypes, typeMembers,
    // declAnnotations) on its own: the .roc module record uses this without
    // the by-value write()'s name/vars framing.
    void writeMetadata(std::ostream& out) const;
    void readMetadata(std::istream& in);

    void trace(ValueVisitor& visitor) const override;
    void dropReferences() override;

private:
    std::unordered_map<int32_t, std::pair<ustring, ustring>> moduleAliases;
};

inline bool isModuleType(const Value& v) { return isObjType(v, ObjType::Type) && (asTypeSpec(v)->typeValue == ValueType::Module); }
inline ObjModuleType* asModuleType(const Value& v) { return static_cast<ObjModuleType*>(v.asObj()); }

// A builtin module, or a type one exports, named instead of written out: what
// writeValue() records for it outside a .roc. Its native functions can't be
// serialized, and every process has its own. symbol is empty for a module.
struct BuiltinRef {
    ustring module;
    ustring symbol;
};
// v's name as a builtin module or a builtin module's type; none for anything else.
std::optional<BuiltinRef> builtinRefOf(const Value& v);

unique_ptr<ObjModuleType, UnreleasedObj> newModuleTypeObj(const ustring& typeName);





//
// object instance

// Forensic allocator for the property map's INTERNAL allocations (buckets and
// nodes). The browser fault aborts inside free() while ~unordered_map releases
// exactly those, and quarantining the map OBJECT does not cover them -- they
// are separate allocations. Under ROXAL_FC_QUARANTINE this poisons each block
// and retains it, so the address can never be recycled: a fault that survives
// is not a use-after-free of this container, and a poison that comes back
// modified names one.
#if defined(ROXAL_GC_FORENSICS) && !defined(ROXAL_GC_FORENSICS_FIELDS_ONLY)
void roxalForensicRetainNode(void* p, std::size_t bytes);
// Redzone bookkeeping for the property map's own allocations. If a NEIGHBOURING
// allocation overruns into a live map node or bucket array, the guard bytes
// change and the periodic sweep reports it -- naming the victim and the offset
// -- instead of the corruption surfacing later as a bad pointer inside free().
inline constexpr std::size_t kForensicRedzone = 32;   // multiple of 16: keeps alignment
void roxalForensicNoteLiveBlock(void* base, std::size_t payload);
void roxalForensicForgetLiveBlock(void* base);
// Returns false if either guard band was modified.
bool roxalForensicCheckRedzones(void* base, std::size_t payload, const char* when);

template<class T>
struct ForensicNodeAlloc {
    using value_type = T;
    ForensicNodeAlloc() noexcept = default;
    template<class U> ForensicNodeAlloc(const ForensicNodeAlloc<U>&) noexcept {}
    T* allocate(std::size_t n) {
        const std::size_t payload = n * sizeof(T);
        if (!roxalForensicOn(ROXAL_FC_QUARANTINE))
            return static_cast<T*>(::operator new(payload));
        char* base = static_cast<char*>(::operator new(payload + 2 * kForensicRedzone));
        std::memset(base, 0xAB, kForensicRedzone);
        std::memset(base + kForensicRedzone + payload, 0xAB, kForensicRedzone);
        roxalForensicNoteLiveBlock(base, payload);
        return reinterpret_cast<T*>(base + kForensicRedzone);
    }
    void deallocate(T* p, std::size_t n) noexcept {
        const std::size_t payload = n * sizeof(T);
        if (!roxalForensicOn(ROXAL_FC_QUARANTINE)) { ::operator delete(p); return; }
        char* base = reinterpret_cast<char*>(p) - kForensicRedzone;
        roxalForensicCheckRedzones(base, payload, "deallocate");
        roxalForensicForgetLiveBlock(base);
        roxalForensicRetainNode(base, payload + 2 * kForensicRedzone);
    }
    template<class U> bool operator==(const ForensicNodeAlloc<U>&) const noexcept { return true; }
    template<class U> bool operator!=(const ForensicNodeAlloc<U>&) const noexcept { return false; }
};
#endif

struct ObjectInstance : public Obj
{
#if defined(ROXAL_GC_FORENSICS) && !defined(ROXAL_GC_FORENSICS_FIELDS_ONLY)
    using PropertyMap = std::unordered_map<int32_t, VariablesMap::MonitoredValue,
        std::hash<int32_t>, std::equal_to<int32_t>,
        ForensicNodeAlloc<std::pair<const int32_t, VariablesMap::MonitoredValue>>>;
#else
    using PropertyMap = std::unordered_map<int32_t, VariablesMap::MonitoredValue>;
#endif

    ObjectInstance(const Value& objectType);
    virtual ~ObjectInstance();

    // Bare instance: the type is set and `properties` adopted as-is; no
    // property default is evaluated or cloned.  For the paths that fill the
    // map themselves -- clone(), shallowClone(), deserialization.  The full
    // constructor would clone every default (recursively, through nested
    // object types) only for the result to be overwritten, and a version save
    // (shallowClone) has to stay O(1).  A null `properties` means a fresh
    // empty map.
    struct BareTag {};
    ObjectInstance(const Value& objectType, ptr<PropertyMap> properties, BareTag);
    static unique_ptr<ObjectInstance, UnreleasedObj> newBare(const Value& objectType,
                                                             ptr<PropertyMap> properties = nullptr);

    Value instanceType;

    // Property access by hash
    // Non-const version triggers ensureUnique() because callers may write through
    // the returned pointer (e.g. resolveConstChild caching).
    VariablesMap::MonitoredValue* findProperty(int32_t hash) {
        ensureUnique();
        auto it = properties_->find(hash);
        return (it != properties_->end()) ? &it->second : nullptr;
    }
    const VariablesMap::MonitoredValue* findProperty(int32_t hash) const {
        auto it = properties_->find(hash);
        return (it != properties_->end()) ? &it->second : nullptr;
    }
    bool hasProperty(int32_t hash) const { return properties_->contains(hash); }
    // Returns a reference to the slot, creating it if it doesn't exist (like operator[])
    VariablesMap::MonitoredValue& propertySlot(int32_t hash);       // MVCC-guarded
    // Assign a property; returns true if the value actually changed (from
    // MonitoredValue::assign, which gates unchanged writes). MVCC-guarded.
    bool assignProperty(int32_t hash, const Value& value);
    void emplaceProperty(int32_t hash, VariablesMap::MonitoredValue mv);  // MVCC-guarded
    void clearProperties() { ensureUnique(); properties_->clear(); }

    // convenience methods for property access by name (e.g. for builtin method implementations)
    Value getProperty(const ustring& name) const;
    Value getProperty(const std::string& name) const { return getProperty(toUnicodeString(name)); }
    Value getProperty(const char* name) const { return getProperty(toUnicodeString(name)); }
    void setProperty(const ustring& name, Value value);  // MVCC-guarded
    void setProperty(const std::string& name, Value value) { setProperty(toUnicodeString(name), value); }
    void setProperty(const char* name, Value value) { setProperty(toUnicodeString(name), value); }

    Value ensurePropertySignal(int32_t nameHash, const std::string& signalName);
    Value ensurePropertySignal(const ustring& name, const std::string& signalName)
      { return ensurePropertySignal(name.hashCode(), signalName); }

    // Register a C++ observer fired (synchronously, on assign) when property
    // `nameHash` changes — WITHOUT creating a full dataflow signal. Creates a
    // lightweight ObjChangeNotifier in the slot, or attaches to an existing
    // signal/notifier. MVCC-guarded. (The qt module uses this to bind property
    // changes to QML without engaging the dataflow engine.)
    [[nodiscard]] Subscription observePropertyChange(int32_t nameHash, const std::string& name,
                                                     ChangeNotifier::Callback callback);

    unique_ptr<Obj, UnreleasedObj> clone(roxal::ptr<CloneContext> ctx) const override;
    unique_ptr<Obj, UnreleasedObj> shallowClone() const override;

    void write(std::ostream& out, roxal::ptr<SerializationContext> ctx = nullptr) const override;
    void read(std::istream& in, roxal::ptr<SerializationContext> ctx = nullptr) override;

    void trace(ValueVisitor& visitor) const override;
    void dropReferences() override;

private:
    ptr<PropertyMap> properties_;
    // Allocation of the property map goes through here so a forensic build can
    // give it a deleter that RETAINS the block (see roxalForensicRetainContainer):
    // an address that is never recycled turns an ambiguous "released twice"
    // report into proof.
    static ptr<PropertyMap> newPropertyMap() {
#if defined(ROXAL_GC_FORENSICS) && !defined(ROXAL_GC_FORENSICS_FIELDS_ONLY)
        if (roxalForensicOn(ROXAL_FC_QUARANTINE))
            return ptr<PropertyMap>(std::shared_ptr<PropertyMap>(
                new PropertyMap(), [](PropertyMap* m) {
                    m->~PropertyMap();
                    roxalForensicRetainContainer(m, sizeof(PropertyMap));
                }));
#endif
        return make_ptr<PropertyMap>();
    }
    static ptr<PropertyMap> newPropertyMap(const PropertyMap& from) {
#if defined(ROXAL_GC_FORENSICS) && !defined(ROXAL_GC_FORENSICS_FIELDS_ONLY)
        if (roxalForensicOn(ROXAL_FC_QUARANTINE))
            return ptr<PropertyMap>(std::shared_ptr<PropertyMap>(
                new PropertyMap(from), [](PropertyMap* m) {
                    m->~PropertyMap();
                    roxalForensicRetainContainer(m, sizeof(PropertyMap));
                }));
#endif
        return make_ptr<PropertyMap>(from);
    }
    void ensureUnique() {
#if defined(ROXAL_GC_FORENSICS) && !defined(ROXAL_GC_FORENSICS_FIELDS_ONLY)
        if (control && control->cloneInProgress.load(std::memory_order_acquire))
            roxalForensicMutationDuringCollection(
                "COW RACE: ensureUnique() during createFrozenSnapshot root clone", this);
#endif
        if (properties_.use_count() > 1)
            properties_ = newPropertyMap(*properties_);
    }
};

inline bool isObjectInstance(const Value& v) { return isObjType(v, ObjType::Instance); }
inline ObjectInstance* asObjectInstance(const Value& v) { return static_cast<ObjectInstance*>(v.asObj()); }

unique_ptr<ObjectInstance, UnreleasedObj> newObjectInstance(const Value& objectType);

/// Quantity extraction for vector construction and orient.
/// If v is a sys.quantity object, extracts the SI canonical value into siValue
/// and the 4-element dimension vector into dims, returning true.
/// If v is a bare zero (int or real == 0), returns true with siValue=0 and dims left unchanged
/// (compatible with any dimension).
/// Otherwise returns false.
/// When requireMatchingDims is true, a quantity whose dims don't match the running dims
/// (after isDimensioned has been set by a prior call) throws std::runtime_error.
/// When false, mixed dims are accepted and dims is updated to the latest extracted dims.
bool tryExtractQuantity(const Value& v, double& siValue, std::array<int32_t,4>& dims, bool& isDimensioned, bool requireMatchingDims = true);


//
// actor instance

struct ActorInstance : public Obj
{
    struct UninitializedTag {};

    ActorInstance(UninitializedTag);
    ActorInstance(const Value& objectType);
    virtual ~ActorInstance();

    void initialize(const Value& objectType);

    Value instanceType;

    // Property access by hash (same API as ObjectInstance)
    VariablesMap::MonitoredValue* findProperty(int32_t hash) {
        auto it = properties.find(hash);
        return (it != properties.end()) ? &it->second : nullptr;
    }
    const VariablesMap::MonitoredValue* findProperty(int32_t hash) const {
        auto it = properties.find(hash);
        return (it != properties.end()) ? &it->second : nullptr;
    }
    bool hasProperty(int32_t hash) const { return properties.contains(hash); }
    VariablesMap::MonitoredValue& propertySlot(int32_t hash);       // MVCC-guarded
    void assignProperty(int32_t hash, const Value& value);          // MVCC-guarded
    void emplaceProperty(int32_t hash, VariablesMap::MonitoredValue mv);  // MVCC-guarded
    void clearProperties() { properties.clear(); }

    Value ensurePropertySignal(int32_t nameHash, const std::string& signalName);

    // Same contract as ObjectInstance::observePropertyChange, with one caveat:
    // the callback fires on the writing thread, which for actor properties is
    // the actor's own thread.
    [[nodiscard]] Subscription observePropertyChange(int32_t nameHash, const std::string& name,
                                                     ChangeNotifier::Callback callback);

    // Returns a future resolved with the queued method's result, or nil for proc methods
    Value queueCall(const Value& callee, const CallSpec& callSpec, Value* argsStackTop,
                    bool forceCompletionFuture = false);


    // queue of actor method calls
    //  each is a callee and parameters
    // (serviced in thread created by Thread::act() )
    struct MethodCallInfo {
        Value callee;
        std::vector<Value> args;
        ptr<std::promise<Value>> returnPromise;
        Value returnFuture;
        CallSpec callSpec;
        OutputRoute outputRoute;

        bool valid() const { return !callee.isNil(); }
    };
    atomic_queue<MethodCallInfo> callQueue;

    std::mutex queueMutex;
    std::condition_variable queueConditionVar;

    // Written by the actor worker at startup, read by any caller deciding
    // self-call vs queueCall: must be atomic (TSan-verified race otherwise --
    // a torn read could misroute a cross-actor call as a self-call).
    std::atomic<std::thread::id> thread_id { std::thread::id{} };
    weak_ptr<Thread> thread;
    std::atomic<bool> alive{false}; // true while actor OS thread is running; guards queueCall

#ifdef ROXAL_COMPUTE_SERVER
    bool isRemote { false };
    int64_t remoteActorId { 0 };
    weak_ptr<ComputeConnection> remoteConn;
    // Keep the transport alive until a connection cache/registry exists.
    ptr<ComputeConnection> remoteConnHold;
#endif

    unique_ptr<Obj, UnreleasedObj> clone(roxal::ptr<CloneContext> ctx) const override { throw std::runtime_error("cannot clone actor instances"); }

    void write(std::ostream& out, roxal::ptr<SerializationContext> ctx = nullptr) const override;
    void read(std::istream& in, roxal::ptr<SerializationContext> ctx = nullptr) override;

    void trace(ValueVisitor& visitor) const override;
    void dropReferences() override;

private:
    std::unordered_map<int32_t, VariablesMap::MonitoredValue> properties;
};

inline bool isActorInstance(const Value& v) { return isObjType(v, ObjType::Actor); }
inline ActorInstance* asActorInstance(const Value& v) { return static_cast<ActorInstance*>(v.asObj()); }

unique_ptr<ActorInstance, UnreleasedObj> newActorInstance(const Value& objectType);
unique_ptr<ActorInstance, UnreleasedObj> newActorInstance(ActorInstance::UninitializedTag);

#ifdef ROXAL_COMPUTE_SERVER
Value makeRemoteActor(const Value& actorType, int64_t remoteId, ptr<ComputeConnection> conn);
#endif



//
// method closure bound to object|actor instance

struct ObjBoundMethod : public Obj
{
    ObjBoundMethod(const Value& instance, const Value& closure);
    virtual ~ObjBoundMethod();

    Value receiver;
    Value method;

    unique_ptr<Obj, UnreleasedObj> clone(roxal::ptr<CloneContext> ctx) const override;

    void write(std::ostream& out, roxal::ptr<SerializationContext> ctx = nullptr) const override;
    void read(std::istream& in, roxal::ptr<SerializationContext> ctx = nullptr) override;

    void trace(ValueVisitor& visitor) const override;
    void dropReferences() override;
};

inline bool isBoundMethod(const Value& v) { return isObjType(v, ObjType::BoundMethod); }
inline ObjBoundMethod* asBoundMethod(const Value& v) { return static_cast<ObjBoundMethod*>(v.asObj()); }

inline unique_ptr<ObjBoundMethod, UnreleasedObj> newBoundMethodObj(const Value& instance, const Value& closure) {
#ifdef DEBUG_BUILD
    return newObj<ObjBoundMethod>(__func__, __FILE__, __LINE__, instance, closure);
#else
    return newObj<ObjBoundMethod>(instance, closure);
#endif
}

//
// OverloadSet — a name bound to multiple closures distinguished by parameter
// signature. Constructed at module init by DefineModuleOverload opcodes;
// resolved at call sites by OverloadResolver. Names with exactly one
// declaration bind to a plain closure (no OverloadSet allocated).
//
struct ObjOverloadSet : public Obj
{
    ObjOverloadSet(const ustring& name);
    virtual ~ObjOverloadSet();

    ustring name;
    std::vector<Value> closures;        // each entry is an ObjClosure*
    bool importedFromModule = false;    // true if populated by ImportModuleVars

    // Append a closure. Caller is responsible for ensuring the new closure's
    // parameter signature is distinguishable from the existing ones (validated
    // at the DefineModuleOverload opcode handler).
    void add(const Value& closure) { closures.push_back(closure); }

    // If exactly one overload, return it; else nilVal().
    Value asSingle() const { return closures.size() == 1 ? closures[0] : Value::nilVal(); }

    unique_ptr<Obj, UnreleasedObj> clone(roxal::ptr<CloneContext> ctx) const override;

    void write(std::ostream& out, roxal::ptr<SerializationContext> ctx = nullptr) const override;
    void read(std::istream& in, roxal::ptr<SerializationContext> ctx = nullptr) override;

    void trace(ValueVisitor& visitor) const override;
    void dropReferences() override;
};

inline bool isOverloadSet(const Value& v) { return isObjType(v, ObjType::OverloadSet); }
inline ObjOverloadSet* asOverloadSet(const Value& v) { return static_cast<ObjOverloadSet*>(v.asObj()); }

inline unique_ptr<ObjOverloadSet, UnreleasedObj> newOverloadSetObj(const ustring& name) {
#ifdef DEBUG_BUILD
    return newObj<ObjOverloadSet>(__func__, __FILE__, __LINE__, name);
#else
    return newObj<ObjOverloadSet>(name);
#endif
}

//
// native method bound to builtin instance

struct ObjBoundNative : public Obj
{
    ObjBoundNative(const Value& instance, NativeFn fn, bool proc = false,
                   ptr<roxal::type::Type> funcType=nullptr,
                   std::vector<Value> defaults = {},
                   Value declFunction = Value::nilVal())
      : receiver(instance), function(fn), isProc(proc),
        funcType(funcType), defaultValues(std::move(defaults)),
        declFunction(declFunction) { type = ObjType::BoundNative; }
    virtual ~ObjBoundNative() {}

    Value receiver;
    NativeFn function;
    bool isProc;  // true for proc methods, false for func methods
    ptr<roxal::type::Type> funcType;
    std::vector<Value> defaultValues;
    Value declFunction; // ObjFunction for default arg expressions

    unique_ptr<Obj, UnreleasedObj> clone(roxal::ptr<CloneContext> ctx) const override;

    void write(std::ostream& out, roxal::ptr<SerializationContext> ctx = nullptr) const override;
    void read(std::istream& in, roxal::ptr<SerializationContext> ctx = nullptr) override;

    void trace(ValueVisitor& visitor) const override;
    void dropReferences() override;
};

inline bool isBoundNative(const Value& v) { return isObjType(v, ObjType::BoundNative); }
inline ObjBoundNative* asBoundNative(const Value& v) { return static_cast<ObjBoundNative*>(v.asObj()); }
inline unique_ptr<ObjBoundNative, UnreleasedObj> newBoundNativeObj(const Value& instance, NativeFn fn, bool isProc = false,
                                         ptr<roxal::type::Type> funcType=nullptr,
                                         std::vector<Value> defaults = {},
                                         Value declFunction = Value::nilVal()) {
    #ifdef DEBUG_BUILD
    return newObj<ObjBoundNative>(__func__, __FILE__, __LINE__, instance, fn, isProc, funcType, std::move(defaults), declFunction);
    #else
    return newObj<ObjBoundNative>(instance, fn, isProc, funcType, std::move(defaults), declFunction);
    #endif
}






#ifdef DEBUG_BUILD
void testObjectValues();
#endif



} // namespace
