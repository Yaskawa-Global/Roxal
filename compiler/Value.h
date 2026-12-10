#pragma once
#include <atomic>
#include <optional>
#include "SimpleMarkSweepGC.h"
#include <unordered_map>
#include <future>
#include <functional>
#include <vector>
#include <tuple>
#include <cassert>
#include <ostream>
#include <istream>
#include <stdexcept>
#include <string>

#include <core/common.h>
#include <core/memory.h>
#include <core/types.h>
#include <Eigen/Dense>
#include <Eigen/Geometry>

// #if USE_GC_SGCL
// #include <core/sgcl/sgcl.h>
// #endif

#include "ObjControl.h"


// forwards
namespace df {
    class DataflowEngine;
    class Signal;
}


namespace roxal {

/// Result of a non-blocking future resolution attempt.
enum class FutureStatus { Resolved, Pending, Error };

// Forward declaration for tensor dtype
enum class TensorDType : uint8_t;

class VM;
class Value;
struct Obj;
struct ObjString;
struct ObjFunction;
struct ArgsView;
using NativeFn = std::function<Value(VM&, ArgsView)>;

class ValueVisitor {
public:
    virtual ~ValueVisitor() = default;

    /// Visit a strong reference held in a Value payload.
    virtual void visit(const Value& value) = 0;
};


enum class ValueType {
    // Values used for NAN type tag:
    Nil   = 1, // 0001 (both a type and singular value)
    // Bool False 0010
    // Bool True  0011
    Bool  = 4, // 0100
    Byte,      // 0101
    Int,       // 0110
    Real,      // 0111
    Decimal,   // 1000
    Enum,      // 1001
    Type,      // 1010

    // Obj (pointer) types
    String,
    Range,
    List,
    Dict,
    Vector,
    Matrix,
    Signal,
    Tensor,
    Orient,
    Object,
    Actor,
    Module,
    Event,
    Function,
    Closure,
    Upvalue,
    QtObject,  // qt module: QObject handle (dynamic property/method dispatch)
    JsValue,   // dom module (wasm): JS handle (dynamic property/method dispatch)
    Boxed = 0xff // not used with NAN tagging
};

std::string to_string(ValueType t);

/// True when nil is a valid coercion target for this type.
/// nil is the natural absence-of-value for types whose user-facing semantics
/// are reference-identity (you hold a handle, and "no handle yet" is meaningful).
/// Rejected for types that have a natural value-shaped identity (empty range,
/// zero vector, identity orient) since those should default to a constructed
/// value, not nil.
inline bool isNilAcceptableTargetType(ValueType t) {
    switch (t) {
        case ValueType::String:
        case ValueType::List:
        case ValueType::Dict:
        case ValueType::Object:
        case ValueType::Actor:
        case ValueType::Signal:
        case ValueType::Event:
        case ValueType::Function:
        case ValueType::Closure:
        case ValueType::Tensor:
        case ValueType::Module:
        // A JS handle is reference-identity, and "no handle" is routinely
        // meaningful: document.get_element_by_id() of a missing id is null.
        case ValueType::JsValue:
            return true;
        default:
            return false;
    }
}


// GC root: deserialization builds object graphs whose only reference for a
// while is idToObj (raw pointers) plus in-flight C++ locals -- a collection
// mid-read (module cache load, remote value decode) would sweep the
// partially linked objects.  Every context self-registers via GCRootBase
// (on the creating thread, see GCRootBase::ScopedRegistration) and traces its
// registered objects for its whole lifetime.  A context must be destroyed on
// the thread that created it.
struct ModuleLinkTable;

struct SerializationContext : public GCRootBase {
    SerializationContext() = default;
    ~SerializationContext() override = default;
    // final is load-bearing: the base SerializationContext registers before a
    // derived NetworkSerializationContext's fields exist.  Its root callback
    // may therefore inspect only this fully initialized base payload.
    void traceRoot(ValueVisitor& visitor) const final;
    std::unordered_map<const Obj*, uint64_t> objToId;
    std::unordered_map<uint64_t, Obj*> idToObj;
    // Strong refs backing idToObj for the context's lifetime: a
    // deserialized placeholder can lose its last graph reference mid-read
    // (slot overwritten) while later back-references still resolve through
    // idToObj -- without this hold the reclaimer destroys it first.
    // Traced via traceRoot (this struct is a GC root), so the sweep cannot
    // take them either.
    std::vector<Value> retained;
    uint64_t nextId = 1;

    // Module linking for a .roc: a cache never contains a module by value.
    // The module being cached is written as a "self" reference, each of its
    // direct dependencies as its index in the file's dependency table, and
    // any other module is an error (it would mean a foreign module's code
    // leaked into this module's graph).  Set by the cache writer and reader
    // (RoxalCompiler); null for network serialization, which writes builtin
    // modules (and their types) by name and other modules by value.  Traced
    // by traceRoot.  (Defined after Value, which is incomplete here.)
    std::unique_ptr<ModuleLinkTable> link;
    static constexpr uint32_t ModuleLinkSelf = 0xFFFFFFFFu;

    // Without a link table: the type objects written so far that are builtin
    // modules or builtin modules' types, by name (module, symbol), so that a
    // type written many times is looked up once.  An empty module name marks
    // any other type object.
    std::unordered_map<const Obj*, std::pair<ustring, ustring>> builtinRefs;

private:
    // MUST remain last: unregister before retained/id maps are destroyed.
    // Scoped: a context lives for one serialize/deserialize call on one
    // thread, which keeps it usable from real-time (sliced) execution.
    ScopedRegistration registration_ { *this };
};

struct CloneContext {
    std::unordered_map<const Obj*, Obj*> originalToClone;
};


// If Values are real (IEEE C++ double), then no bit conversions necessary
//  IEEE Quiet NAN values are used to place type tag in mantissa (bits 46..49)
//  If type is nil or bool tag is also literal value
//  If type is other value types, value is stored in lower bits (max 32bits)
//  If type if object, sign bit is set and pointer is stored in lower 48 bits
//  The enum type is an exception - it is a value type with complex type information:
//   the lower 32bits are divided into lower 16bits holding the enum int16_t value and the
//   upper 16bits holding an enum type id, used to lookup the enum type information from a global table

// All IEEE doubles are Quiet NANs if these bits are all 1:
const uint64_t QNAN = ((uint64_t)0x7ffc000000000000);
const uint64_t SignBit = ((uint64_t)0x8000000000000000);
// Bit 49 is unused in the NAN object representation.  Use it for the weak
// reference flag when the value holds an object pointer.
const uint64_t WeakMask = uint64_t(1) << 49;
// Bit 48 flags a const (immutable snapshot) reference to an object.
// Const refs participate in normal strong ref counting (keep the object alive).
const uint64_t ConstMask = uint64_t(1) << 48;

const int TypeTagOffset = 46;
const uint64_t TypeTag = uint64_t(0xf) << TypeTagOffset;


// Use type-tag as literal value for nil, true and false
const uint64_t TagNil   = uint64_t(ValueType::Nil) << TypeTagOffset; // 0001
const uint64_t TagFalse = uint64_t(2) << TypeTagOffset; // 0010
const uint64_t TagTrue  = uint64_t(3) << TypeTagOffset; // 0011
const uint64_t TagByte  = uint64_t(ValueType::Byte) << TypeTagOffset;
const uint64_t TagInt   = uint64_t(ValueType::Int) << TypeTagOffset;
const uint64_t TagDecimal = uint64_t(ValueType::Decimal) << TypeTagOffset;
const uint64_t TagEnum  = uint64_t(ValueType::Enum) << TypeTagOffset;
const uint64_t TagType  = uint64_t(ValueType::Type) << TypeTagOffset;


//ValueType valueType(ValueType t); // value type (ignoring boxing - so primitive type if boxed)

class Value;
// Binary serialization helpers
void writeValue(std::ostream& out, const Value& v,
                roxal::ptr<SerializationContext> ctx = nullptr);
Value readValue(std::istream& in, roxal::ptr<SerializationContext> ctx = nullptr);
bool isObjPrimitive(const Value& v); // forward from Object.h



// Value must remain exactly 64 bits in size so it can be passed by value
// efficiently.  Consequently it cannot have a vtable or additional members.
class Value {
public:
    /// @brief Default constructor. Initializes the value to Nil.
    Value() : val(QNAN | TagNil) {}
    static inline Value nilVal() { return Value(); }

    /// @brief Constructs a boolean value.
    /// @param b The boolean value.
    explicit Value(bool b) { val.store(b ? (QNAN | TagTrue) : (QNAN | TagFalse), std::memory_order_release); }
    static inline Value boolVal(bool b) { return Value(b); }
    static inline Value trueVal() { return Value(true); }
    static inline Value falseVal() { return Value(false); }
    static Value boxedBoolVal(bool b);

    /// @brief Constructs a byte value.
    /// @param b The byte value.
    explicit Value(uint8_t b) { val.store(QNAN | TagByte | static_cast<uint64_t>(b), std::memory_order_release); }
    static inline Value byteVal(uint8_t b) { return Value(b); }
    static Value boxedByteVal(uint8_t b);

    /// @brief Constructs an integer value (inline 32-bit storage). Prefer intVal() to handle boxing.
    /// @param i The integer value.
    explicit Value(int32_t i) { val.store(QNAN | TagInt | static_cast<uint64_t>(static_cast<uint32_t>(i)), std::memory_order_release); }
    static Value intVal(int64_t i);
    static Value boxedIntVal(int64_t i);

    /// @brief Constructs a real value.
    /// @param r The real value.
    explicit Value(double r) { val.store(*reinterpret_cast<uint64_t*>(&r), std::memory_order_release); }
    static inline Value realVal(double r) { return Value(r); }
    static Value boxedRealVal(double r);

    /// @brief Constructs a value of the specified builtin type.
    /// @param bt The builtin type.
    explicit Value(ValueType bt) { val.store(QNAN | TagType | uint64_t(bt), std::memory_order_release); }
    static inline Value typeVal(ValueType bt) { return Value(bt); }
    static Value boxedTypeVal(ValueType bt);

    /// @brief Constructs a value from an object pointer.
    /// @tparam D deleter type for the unique_ptr
    /// @param o The object managed by a unique_ptr.
    template<class D>
    explicit Value(unique_ptr<Obj, D> o);

    explicit Value(int16_t enumLabelValue, uint16_t enumTypeId)
        { val.store(QNAN | TagEnum | (0xffffffff & (enumLabelValue | (uint64_t(enumTypeId) << 16))), std::memory_order_release); }
    static inline Value enumVal(int16_t labelVal, uint16_t enumTypeId) { return Value(labelVal, enumTypeId); }


    //
    // Builtin reference type constructors

    template<class T, class D>
    static Value objVal(unique_ptr<T, D> o) {
        static_assert(std::is_base_of<Obj, T>::value, "T must be Obj or a subclass of Obj");
        unique_ptr<Obj, D> base(std::move(o));
        return Value(std::move(base));
    }
    // Warning: do not use objRef(Obj*) to wrap a raw Obj* in a Value if it was extracted from
    //  an existing Value using asObj() or helpers - this will lead to two independent Values managing the same Obj* and double-free errors.
    //  Use strongRef() if needing a new Value from an existing weakRef() Value (it will return nilVal() if the object is gone).
    static Value objRef(Obj* o);

    static Value stringVal(const ustring& s); // ObjString

    static Value rangeVal();  // ObjRange
    static Value rangeVal(const Value& start, const Value& stop, const Value& step, bool closed);

    static Value listVal();   // ObjList
    static Value listVal(const Value& r); // from range
    static Value listVal(const std::vector<Value>& elts);
    static Value listVal(std::vector<uint8_t>&& bytes);  // packed byte list

    static Value dictVal();   // ObjDict
    static Value dictVal(const std::vector<std::pair<Value,Value>>& entries);

    static Value vectorVal(); // ObjVector
    static Value vectorVal(int32_t size);
    static Value vectorVal(const Eigen::VectorXd& values);

    static Value matrixVal(); // ObjMatrix
    static Value matrixVal(int32_t rows, int32_t cols);
    static Value matrixVal(const Eigen::MatrixXd& values);

    static Value orientVal(); // ObjOrient (identity quaternion)
    static Value orientVal(const Eigen::Quaterniond& q);

    static Value tensorVal(); // ObjTensor
    static Value tensorVal(const std::vector<int64_t>& shape, TensorDType dtype);
    static Value tensorVal(const std::vector<int64_t>& shape, const std::vector<double>& data, TensorDType dtype);

    static Value signalVal(roxal::ptr<df::Signal> s); // ObjSignal
    // Borrowed (non-owning) signal wrapper: safe for introspection to hand
    // out — dropping it never triggers wrapper-refcount pipeline teardown.
    static Value signalRefVal(roxal::ptr<df::Signal> s);

    static Value eventVal(); // ObjEventType
    static Value eventInstanceVal(const Value& eventType, std::unordered_map<int32_t, Value> payload = {}); // ObjEventInstance

    static Value libraryVal(void* handle); // ObjLibrary

    static Value foreignPtrVal(void* ptr); // ObjForeignPtr

    static Value fileVal(roxal::ptr<std::fstream> f, bool binary = false); // ObjFile

    static Value exceptionVal(Value message = Value::nilVal(),
                              Value exType = Value::nilVal(),
                              Value stackTrace = Value::nilVal(),
                              Value detail = Value::nilVal()); // ObjException

    static Value functionVal(const ustring& name,
                             const ustring& packageName,
                             const ustring& moduleName,
                             const ustring& sourceName); // ObjFunction

    static Value upvalueVal(Value* v); // ObjUpvalue

    static Value closureVal(const Value& function); // ObjClosure

    static Value futureVal(const std::shared_future<Value>& fv,
                           ptr<type::Type> promisedType = nullptr); // ObjFuture

    static Value nativeVal(NativeFn function, void* data=nullptr,
                           ptr<roxal::type::Type> funcType=nullptr,
                           std::vector<Value> defaults = {}); // ObjNative

    static Value typeSpecVal(ValueType t); // primitive ObjTypeSpec

    static Value objectTypeVal(const ustring& typeName, bool isActor, bool isInterface = false, bool isEnumeration = false); // ObjObjectType

    static Value moduleTypeVal(const ustring& typeName); // ObjModuleType

    static Value objectInstanceVal(const Value& objectType); // ObjectInstance

    static Value actorInstanceVal(const Value& objectType);  // ActorInstance

    static Value boundMethodVal(const Value& instance, const Value& closure); // ObjBoundMethod

    static Value boundNativeVal(const Value& instance, NativeFn fn, bool isProc = false, // ObjBoundNative
                                ptr<roxal::type::Type> funcType=nullptr,
                                std::vector<Value> defaults = {},
                                Value declFunction = Value::nilVal());


    /// @brief Copy constructor.
    /// @param v The value to copy.
    Value(const Value& v)
    {
        // relaxed/release: cross-thread Value publication is synchronized by
        // locks or GC safepoints; a seq_cst store here is an mfence on every
        // Value copy in the interpreter
        val.store(v.val.load(std::memory_order_relaxed), std::memory_order_release);
        if (isObj() || isBoxed()) {
            if (isWeak()) incWeakObj();
            else incRefObj();
        }
    }

    /// @brief Assignment operator.
    /// @param v The value to assign.
    /// @return The assigned value.
    Value& operator=(const Value& v)
    {
        bool wasWeak = isWeak();
        if (isObj() || isBoxed()) {
            if (wasWeak) decWeakObj();
            else decRefObj();
        }

        val.store(v.val.load(std::memory_order_relaxed), std::memory_order_release);
        if (isObj() || isBoxed()) {
            if (isWeak()) incWeakObj();
            else incRefObj();
        }

        return *this;
    }


    /// @brief Destructor. Will decrement the reference count of objects.
    ~Value() {
        if (isObj() || isBoxed()) {
            if (isWeak()) decWeakObj();
            else decRefObj();
        }
    }


    /// @brief Boxes the value into an object if it is a primitive type.
    void box();

    /// @brief Unboxes the value from an object if it is boxed.
    void unbox();

    // The weak and const flags live in bits 49 and 48, which belong to the
    // type tag of a primitive (Decimal/Enum/Type carry bit 49; Int and Byte
    // carry bit 48) and to the mantissa of a real.  So both predicates are
    // only meaningful on an object value, and are false for anything else.
    bool isWeak() const {
        uint64_t v = val.load(std::memory_order_relaxed);
        return (v & WeakMask) != 0 && (v & (SignBit | QNAN)) == (SignBit | QNAN);
    }
    Value weakRef() const;
    Value strongRef() const;

    bool isConst() const {
        uint64_t v = val.load(std::memory_order_relaxed);
        return (v & ConstMask) != 0 && (v & (SignBit | QNAN)) == (SignBit | QNAN);
    }
    Value constRef() const;
    Value mutableRef() const;

    /// @brief Checks if the value is boxed.
    /// @return True if the value is boxed, false otherwise.
    bool isBoxed() const { return isObj() && isObjPrimitive(*this); }

    /// @brief Checks if the value is boxable (primitive type that can be boxed).
    /// @return True if the value is boxable, false otherwise.
    bool isBoxable() const { return !isBoxed() && (isBool() || isInt() || isReal()); }

    bool isAlive() const {
        if (!isWeak()) return true;
        ObjControl* c = asControl();
        return c->obj != nullptr && c->strong.load(std::memory_order_relaxed) > 0;
    }

    /// @brief Retrieves the value type.
    /// @return The value type.
    ValueType type() const;

    /// @brief Retrieves the type name of the value.
    /// @return The type name of the value.
    std::string typeName() const;

    /// @brief Checks if the value is Nil.
    /// @return True if the value is Nil, false otherwise.
    inline bool isNil() const { return val == (QNAN | TagNil); }

    inline bool isNonNil() const { return val != (QNAN | TagNil); }

    /// @brief Checks if the value is a boolean.
    /// @return True if the value is a boolean, false otherwise.
    inline bool isBool() const {
        return (val & SignBit) == 0 &&
               ((val | uint64_t(1) << TypeTagOffset) == (QNAN | TagTrue));
    }

    /// @brief Retrieves the value as a boolean.
    /// @param strict If true, performs strict type checking. If false, allows type coercion.
    /// @return The boolean value.
    bool asBool(bool strict=true) const;

    /// @brief Checks if the value is a byte.
    /// @return True if the value is a byte, false otherwise.
    inline bool isByte() const {
        return (val & (SignBit | QNAN | TypeTag)) == (QNAN | TagByte);
    }

    /// @brief Retrieves the value as a byte.
    /// @param strict If true, performs strict type checking. If false, allows type coercion.
    /// @return The byte value.
    uint8_t asByte(bool strict=true) const;

    /// @brief Checks if the value is an integer.
    /// @return True if the value is an integer, false otherwise.
    inline bool isInt() const {
        return (val & (SignBit | QNAN | TypeTag)) == (QNAN | TagInt);
    }

    /// @brief Retrieves the value as an integer.
    /// @param strict If true, performs strict type checking. If false, allows type coercion.
    /// @return The integer value.
    int64_t asInt(bool strict=true) const;

    /// @brief Checks if the value is a real number.
    /// @return True if the value is a real number, false otherwise.
    inline bool isReal() const { return (val&QNAN) != QNAN; }

    /// @brief Retrieves the value as a real number.
    /// @param strict If true, performs strict type checking. If false, allows type coercion.
    /// @return The real value.
    double asReal(bool strict=true) const;

    /// Unchecked accessors for hot interpreter paths: the caller must have
    /// established isInt()/isReal() first (no future/signal/boxed handling).
    inline int64_t asIntUnchecked() const {
        uint64_t i { val.load(std::memory_order_relaxed) & ~(QNAN | TypeTag) };
        return *reinterpret_cast<int32_t*>(&i);
    }
    inline double asRealUnchecked() const {
        uint64_t bits { val.load(std::memory_order_relaxed) };
        return *reinterpret_cast<double*>(&bits);
    }

    /// @brief Checks if the value is a number (integer, real, or byte).
    /// @return True if the value is a number, false otherwise.
    inline bool isNumber() const {
        ValueType t = type();
        return t == ValueType::Int || t == ValueType::Real || t == ValueType::Byte; // TODO: || Decimal
    }

    /// @brief Checks if the value is an integer, INCLUDING one heap-boxed
    /// because it falls outside the inline 32-bit NaN-box payload (see
    /// Value::intVal).  isInt() tests the box tag alone, so it answers false
    /// for those; anything reasoning about the int TYPE wants this instead.
    inline bool isIntValue() const { return type() == ValueType::Int; }

    inline bool isEnum() const {
        return (val & (SignBit | QNAN | TypeTag)) == (QNAN | TagEnum);
    }
    int16_t asEnum() const;
    uint16_t enumTypeId() const {
        #ifdef DEBUG_BUILD
        assert(isEnum());
        #endif
        return uint16_t((val & 0xffff0000) >> 16);
    }

    /// @brief Checks if the value is a type.
    /// @return True if the value is a type, false otherwise.
    inline bool isType() const {
        return (val & (SignBit | QNAN | TypeTag)) == (QNAN | TagType);
    }

    /// @brief Retrieves the value as a type.
    /// @param strict If true, performs strict type checking. If false, allows type coercion.
    /// @return The type value.
    ValueType asType(bool strict=true) const;

    /// @brief Checks if the value is a primitive type (not an object - excludes boxed ObjPrimitive).
    /// @return True if the value is a primitive type, false otherwise.
    inline bool isPrimitive() const {
        return isNil() || isBool() || isInt() || isReal() || isType() || isByte() || isEnum();
    }

    /// @brief Indicates if this value should use value semantics (independent of storage).
    /// @return True for primitives and object types that behave like values.
    inline bool valueSemantics() const {
        if (!isObj())
            return true;
        if (isObjPrimitive(*this))
            return true;
        switch (type()) {
            case ValueType::Vector:
            case ValueType::Matrix:
            case ValueType::Orient:
            case ValueType::Tensor:
                return true;
            default:
                return false;
        }
    }

    /// @brief Indicates if this value should use reference semantics.
    inline bool referenceSemantics() const { return !valueSemantics(); }

    /// @brief Checks if the value is an object.
    /// @return True if the value is an object, false otherwise.
    inline bool isObj() const { return (val & (QNAN | SignBit)) == (QNAN | SignBit); }

    /// @brief Retrieves the value as an object pointer.
    /// @return The object pointer.
    inline Obj* asObj() const {
        #ifdef DEBUG_BUILD
        assert(isObj());
        #endif
        if (isWeak()) {
            ObjControl* c = (ObjControl*)(uintptr_t)(val & ~(SignBit | QNAN | WeakMask | ConstMask));
            return c->obj;
        }
        return (Obj*)(uintptr_t)(val & ~(SignBit | QNAN | WeakMask | ConstMask));
    }

    inline ObjControl* asControl() const {
        #ifdef DEBUG_BUILD
        assert(isObj());
        #endif
        return (ObjControl*)(uintptr_t)(val & ~(SignBit | QNAN | WeakMask | ConstMask));
    }


    // @brief if this Value wraps a future, block until it resolves and replace with the result.
    // @return false if resolving raised a Roxal exception (handled or not).
    bool resolveFuture();

    /// @brief Non-blocking future resolution attempt.  If this Value wraps a
    /// future that is already ready, resolve it in-place and return Resolved.
    /// If not ready, register the current thread as a waiter and return Pending.
    /// If resolving produced an exception, raise it and return Error.
    FutureStatus tryResolveFuture();

    void resolveSignal();
    void resolve();

    /// @brief Equality operator.
    /// @param rhs The right-hand side value to compare.
    /// @return True if the values are equal, false otherwise.
    bool equals(const Value& rhs, bool strict = false) const;
    bool operator==(const Value& rhs) const;
    bool is(const Value& rhs, bool strict = false) const;

    /// @brief Calculates the hash value of the value.
    /// @return The hash value.
    /// @note On 32-bit targets (wasm32) size_t cannot hold the whole 64-bit
    ///       NaN-boxed representation, so hash() folds it -- see Value.cpp.
    size_t hash() const;

    #ifdef DEBUG_BUILD
    uint64_t getVal() const { return val; }
    static void testPrimitiveValues();
    #endif

    /// @brief Creates a deep copy of the value, preserving object graph structure.
    /// @param ctx Clone context for tracking already-cloned objects (handles cycles and shared refs).
    /// @return The cloned value.
    Value clone(ptr<CloneContext> ctx) const;

    /// @brief Determine if this value's type can be converted to another type.
    bool convertibleTo(ValueType to, bool strict=true) const;

    /// @brief Write this value to the given stream using the internal binary format.
    void write(std::ostream& out, roxal::ptr<SerializationContext> ctx = nullptr) const {
        writeValue(out, *this, ctx);
    }

    /// @brief Read a value from the given stream using the internal binary format.
    static Value read(std::istream& in, roxal::ptr<SerializationContext> ctx = nullptr) {
        return readValue(in, ctx);
    }

protected:
    std::atomic_uint64_t val;

    void incRefObj();
    void decRefObj();
    void incWeakObj();
    void decWeakObj();
};

// See SerializationContext::link.
struct ModuleLinkTable {
    Value self;                 // the module being cached
    std::vector<Value> deps;    // by dependency index; nil where not linkable (transitive)
};


// moved from ObjControl.h due to needing complete value type
struct SnapshotToken {
    std::atomic<int32_t> refcount{1};
    uint64_t epoch;
    std::unordered_map<const Obj*, Value> cloneMap; // per-snapshot alias/cycle preservation (weak refs for identity lookup; containers cache strong refs to children)

    explicit SnapshotToken(uint64_t e) : epoch(e) {}

    void incRef() { refcount.fetch_add(1, std::memory_order_relaxed); }
    // Returns true if this was the last ref (caller should delete + update globals)
    bool decRef() { return refcount.fetch_sub(1, std::memory_order_acq_rel) == 1; }
};



// value factories


// create default value for given primitive or builtin
//  (e.g. false:bool. 0:int, 0,0:real, '':string, []:list, {}:dict, nil:object etc )
Value defaultValue(ValueType t);


Value toType(ValueType t, Value v, bool strict=true);

// convert value `v` according to the given type specification. If the
// specification is a builtin type this behaves the same as the above
// `toType(ValueType, Value, bool)` overload. For object or actor type
// specifications the value must be an instance of the specified type or
// one of its subtypes. The value is returned unchanged if compatible,
// otherwise an exception is thrown.
Value toType(const Value& typeSpec, Value v, bool strict=true);

// construct / convert from values (e.g. 'constructor' args) a value of the specified builtin type
//  (for single arg, same as toType(*begin)) - TODO: use C++20 range?
Value construct(ValueType type, std::vector<Value>::const_iterator begin, std::vector<Value>::const_iterator end);


ValueType binaryOpType(Value l, Value r);

// check if a value of type `from` can be converted to `to` according to the
// conversion rules in conversions.md.
bool convertibleTo(ValueType from, ValueType to, bool strict=true);

// run conversion unit tests used by the runtime '_runtests' builtin
std::vector<std::tuple<std::string,bool,std::string>> testConversions();
// run serialization unit tests used by the runtime '_runtests' builtin
std::vector<std::tuple<std::string,bool,std::string>> testValueSerialization();
// run orient conversion tests (TestRefOrient vs Eigen) used by '_runtests'
std::vector<std::tuple<std::string,bool,std::string>> testOrientConversions();

bool isFalsey(const Value& v);
bool isTruthy(const Value& v);


/// Thrown by divide()/mod() when the divisor is zero.
///
/// Derives from std::invalid_argument so that every existing generic
/// `catch (std::exception&)` site keeps its current behaviour unchanged. The
/// VM's Divide/Modulo opcodes catch it specifically and convert it into a
/// catchable Roxal `ZeroDivisionError` exception (see VM::raiseZeroDivisionError),
/// so user code can try/except a division by zero instead of the process dying.
/// Paths that do not run under VM opcode dispatch (dataflow signal ops, module
/// natives) still see it as a plain std::invalid_argument.
class ZeroDivisionError : public std::invalid_argument {
public:
    using std::invalid_argument::invalid_argument;
};


Value negate(Value v);
Value add(Value l, Value r);
Value subtract(Value l, Value r);
Value multiply(Value l, Value r);
Value divide(Value l, Value r);
Value mod(Value l, Value r);

Value band(Value l, Value r);
Value bor(Value l, Value r);
Value bxor(Value l, Value r);
Value bnot(Value v);

// Copy into: shallow copy for reference types
void copyInto(Value& lhs, const Value& rhs);

Value land(Value l, Value r);
Value lor(Value l, Value r);

Value greater(Value l, Value r);
Value less(Value l, Value r);
Value greaterEqual(Value l, Value r);
Value lessEqual(Value l, Value r);
Value equal(Value l, Value r, bool strict = false);
Value notEqual(Value l, Value r, bool strict = false);

// 'in' membership: needle in container (list/dict/string/range).
// Lifts to a derived bool signal when either operand is a signal.
Value in(Value needle, Value container, bool strict = false);

std::string toString(const Value& v);

std::ostream& operator<<(std::ostream& out, const Value& v);





// map of variables to values
//  (use for each mnodule's variables; also maintains builtin globals)
//  (all inline for performance)
/// Tiny test-and-set lock for very short, mostly-uncontended critical
/// sections (VariablesMap accesses: a hash lookup / Value assign). An
/// uncontended acquire/release pair is a few instructions vs. a pthread
/// mutex call pair per module-variable access in the interpreter.
class SpinLock
{
public:
    void lock() noexcept {
        while (flag.test_and_set(std::memory_order_acquire)) {
#if defined(__x86_64__) || defined(__i386__)
            __builtin_ia32_pause();
#endif
        }
    }
    void unlock() noexcept { flag.clear(std::memory_order_release); }

private:
    std::atomic_flag flag = ATOMIC_FLAG_INIT;
};

class VariablesMap
{
public:
    VariablesMap() {}

    struct MonitoredValue {
        MonitoredValue();

        /// Returns true if a change signal has been created.
        bool hasSignal() const { return !signal.isNil(); }

        /// Ensure a monitoring signal exists for this value and return it.
        /// The provided name is used when creating the underlying signal.
        Value ensureSignal(const std::string& signalName);

        /// Assign a new value, notifying listeners if the value actually changed.
        /// @return true if the stored value changed.
        bool assign(const Value& newValue);

        /// Reset the stored signal handle.
        void clearSignal() { signal = Value::nilVal(); }

        Value value;
        Value signal;
    };

    typedef std::pair<ustring, Value> NameValue;

    void clearGlobals()
    {
        std::lock_guard lock(globalsLock);
        globals.clear();
    }

    void clear()
    {
        std::lock_guard lock(varsLock);
        vars.clear();
    }

    // module or global exists?
    bool exists(int32_t nameHash) const
    {
        {
            std::lock_guard lock(varsLock);
            auto it = vars.find(nameHash);
            if (it != vars.end())
                return true;
        }
        {
            std::lock_guard lock(globalsLock);
            auto it = globals.find(nameHash);
            if (it != globals.end())
                return true;
        }
        return false;
    }

    // module or global exists?
    bool exists(const ustring& name) const
      { return exists(name.hashCode()); }

    // global only exists?
    bool existsGlobal(int32_t nameHash) const {
        std::lock_guard lock(globalsLock);
        auto it = globals.find(nameHash);
        return (it != globals.end());
    }

    bool existsGlobal(const ustring& name) const
      { return existsGlobal(name.hashCode()); }


    // return either module or global var, or nothing if not found
    std::optional<Value> load(int32_t nameHash) const
    {
        {
            std::lock_guard lock(varsLock);

            auto it = vars.find(nameHash);
            if (it != vars.end())
                return it->second.second.value;
        }

        // try globals
        {
            std::lock_guard lock(globalsLock);

            auto it = globals.find(nameHash);
            if (it != globals.end())
                return it->second.second.value;
        }
        return {};
    }

    // return either module or global var, or nothing if not found
    std::optional<Value> load(const ustring& name) const
      { return load(name.hashCode()); }


    bool isModuleVar(int32_t nameHash) const
    {
        std::lock_guard lock(varsLock);
        return vars.find(nameHash) != vars.end();
    }

    bool isModuleVar(const ustring& name) const
      { return isModuleVar(name.hashCode()); }


    // store value as var
    //  (module vars only, can't update global builtins)
    // return: was stored (e.g. if exists and overwrite=false, returns false)
    bool store(int32_t nameHash, const ustring& name, const Value& value, bool overwrite=false)
    {
        std::lock_guard lock(varsLock);
        auto it = vars.find(nameHash);
        if (it != vars.end()) {
            if (!overwrite)
                return false;
            it->second.first = name;
            it->second.second.assign(value);
            return true;
        }

        MonitoredValue monitored;
        monitored.value = value;
        vars.insert({nameHash, std::make_pair(name, monitored)});
        return true;
    }

    bool store(const ustring& name, const Value& value, bool overwrite=false)
    { return store(name.hashCode(), name, value, overwrite); }

    bool store(const NameValue& nameValue, bool overwrite=false)
    { return store(nameValue.first.hashCode(), nameValue.first, nameValue.second, overwrite); }

    // only store if module var already exists
    // returns if stored (i.e. exists).  globals not considered
    bool storeIfExists(int32_t nameHash, const ustring& name, const Value& value)
    {
        std::lock_guard lock(varsLock);
        auto it = vars.find(nameHash);
        if (it == vars.end())
            return false;
        it->second.second.assign(value);
        return true;
    }


    // store global var value (will overwrite, module vars not considered)
    void storeGlobal(const ustring& name, const Value& value)
    {
        std::lock_guard lock(globalsLock);
        auto it = globals.find(name.hashCode());
        if (it != globals.end()) {
            it->second.first = name;
            it->second.second.assign(value);
            return;
        }

        MonitoredValue monitored;
        monitored.value = value;
        globals.insert({name.hashCode(), std::make_pair(name, monitored)});
    }

    // ensure there is a change signal for a module or global variable
    Value ensureSignal(int32_t nameHash, const ustring& name,
                       const std::string& signalName)
    {
        {
            std::lock_guard lock(varsLock);
            auto it = vars.find(nameHash);
            if (it != vars.end()) {
                if (it->second.first.isEmpty())
                    it->second.first = name;
                return it->second.second.ensureSignal(signalName);
            }
        }

        {
            std::lock_guard lock(globalsLock);
            auto it = globals.find(nameHash);
            if (it != globals.end()) {
                if (it->second.first.isEmpty())
                    it->second.first = name;
                return it->second.second.ensureSignal(signalName);
            }
        }

        return Value::nilVal();
    }

    Value ensureSignal(const ustring& name, const std::string& signalName)
    {
        return ensureSignal(name.hashCode(), name, signalName);
    }

    // iterate over each module var and call f (with const).  globals not considered.
    void forEach(std::function<void(const NameValue&)> f)
    {
        std::lock_guard lock(varsLock);
        for(const auto& entry : vars) {
            try {
                f(NameValue(entry.second.first, entry.second.second.value));
            }
            catch (...) {}
        }
    }

    std::vector<NameValue> snapshot() const
    {
        std::lock_guard lock(varsLock);
        std::vector<NameValue> copy;
        copy.reserve(vars.size());
        for (const auto& entry : vars) {
            copy.emplace_back(entry.second.first, entry.second.second.value);
        }
        return copy;
    }

    // Bounded page [start, start+count) of the snapshot, under the same
    // lock -- a paged consumer (debugger variables view) must not copy and
    // refcount the whole map to serve one page.  Iteration order of the
    // unchanged map is stable between calls, so consecutive pages compose.
    std::vector<NameValue> snapshotRange(size_t start, size_t count) const
    {
        std::lock_guard lock(varsLock);
        std::vector<NameValue> copy;
        if (start >= vars.size())
            return copy;
        copy.reserve(std::min(count, vars.size() - start));
        size_t i = 0;
        for (const auto& entry : vars) {
            if (i++ < start)
                continue;
            if (copy.size() >= count)
                break;
            copy.emplace_back(entry.second.first, entry.second.second.value);
        }
        return copy;
    }

    std::vector<NameValue> snapshotGlobals() const
    {
        std::lock_guard lock(globalsLock);
        std::vector<NameValue> copy;
        copy.reserve(globals.size());
        for (const auto& entry : globals) {
            copy.emplace_back(entry.second.first, entry.second.second.value);
        }
        return copy;
    }

    template<typename Fn>
    void unsafeForEachModuleVar(Fn&& fn) const
    {
        for (const auto& entry : vars) {
            fn(entry.second);
        }
    }

    template<typename Fn>
    void unsafeForEachModuleVar(Fn&& fn)
    {
        for (auto& entry : vars) {
            fn(entry.second);
        }
    }

    template<typename Fn>
    void unsafeForEachGlobal(Fn&& fn) const
    {
        for (const auto& entry : globals) {
            fn(entry.second);
        }
    }

    // NOTE for the GC root scan: iteration there MUST stay unlocked
    // (unsafeForEach*).  Mutators hold varsLock/globalsLock across
    // GC-touching work (ensureSignal allocates, assign fires callbacks,
    // Value destruction can enter the GC), so a collector -- which holds the
    // GC mutex for the whole collection -- taking these locks would invert
    // the order and deadlock.  Concurrency safety for the scan comes from
    // the GC coverage invariant (all map mutators are parked or
    // participant-covered during a collection), not from these locks.

    // list of module variable names (globals not considered)
    std::vector<ustring> variableNames() const
    {
        std::lock_guard lock(varsLock);
        std::vector<ustring> keys;
        for(const auto& entry : vars)
            keys.push_back(entry.second.first);
        return keys;
    }

protected:
    // map from name ObjString.hash to <name, value> pair
    // TODO: use something other than ustring?? (ObjString* or Value??)
    typedef std::unordered_map<int32_t, std::pair<ustring, MonitoredValue>> VarsMap;

    mutable SpinLock varsLock;
    VarsMap vars;

    static SpinLock globalsLock;
    static VarsMap globals;
};



}
