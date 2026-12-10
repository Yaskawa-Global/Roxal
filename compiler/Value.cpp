#include <cassert>
#include <bitset>
#include <core/common.h>

#include "Value.h"

#include "Object.h"
#include "SimpleMarkSweepGC.h"
#include "dataflow/Signal.h"
#include "dataflow/FuncNode.h"
#include "dataflow/DataflowEngine.h"
#include "Thread.h"
#include "VM.h"
#ifdef ROXAL_COMPUTE_SERVER
#include "ComputeConnection.h"
#endif
#include <core/types.h>
#include <Eigen/Dense>
#include <chrono>
#include <functional>
#include <memory>
#include <utility>
#include <cmath>
#include <sstream>
#include <cstring>
#include <limits>


namespace roxal {
} // namespace roxal


namespace roxal {
    // forward from Object.h
    std::string objToString(const Value& v);
    bool objsEqual(const Value& l, const Value& r);
    static Value signalUnaryOp(const std::string& name,
                               const std::function<Value(Value)>& op,
                               Value v);
}


using namespace roxal;

#ifdef ROXAL_COMPUTE_SERVER
namespace {

Value resolveCanonicalSerializedObjectType(const Value& typeVal)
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

} // namespace
#endif


VariablesMap::MonitoredValue::MonitoredValue()
    : value(Value::nilVal()), signal(Value::nilVal())
{
}

Value VariablesMap::MonitoredValue::ensureSignal(const std::string& signalName)
{
    if (!signal.isNil() && isSignal(signal))
        return signal;   // already a full dataflow signal

    std::string name = signalName.empty() ? std::string("variable") : signalName;
    auto sig = df::Signal::newSourceSignal(0.0, value, name);
    sig->setInternal(true);

    // Upgrade: if a lightweight ChangeNotifier was already observing this property
    // (e.g. a C++ binding), migrate its observers onto the new signal so they keep
    // firing once the property also becomes a Roxal signal (`when … changes`).
    // The slots move intact, so observers' Subscriptions stay valid across the
    // upgrade -- they reference the slot, not the notifier it currently sits in.
    if (!signal.isNil() && isChangeNotifier(signal)) {
        ObjChangeNotifier* cn = asChangeNotifier(signal);
        sig->adoptValueChangedFrom(cn->notifier);
    }

    signal = Value::signalVal(sig);
    return signal;
}

bool VariablesMap::MonitoredValue::assign(const Value& newValue)
{
    if (value.referenceSemantics() && newValue.referenceSemantics()) {
        if (value.asObj() == newValue.asObj())
            return false;
    } else if (value.equals(newValue)) {
        return false;
    }

    value = newValue;

    // Fire whichever change-observer the slot holds (gated above: only on real change).
    if (!signal.isNil()) {
        if (isSignal(signal)) {
            ObjSignal* sigObj = asSignal(signal);
            if (sigObj && sigObj->signal)
                sigObj->signal->set(newValue);
        } else if (isChangeNotifier(signal)) {
            asChangeNotifier(signal)->notifier.notify(TimePoint::currentTime(), ptr<df::Signal>(), newValue);
        }
    }

    return true;
}

template<class D>
Value::Value(unique_ptr<Obj, D> o)
{
    Obj* raw = o.release();
    raw->incRef();
    val = SignBit | QNAN | uint64_t(uintptr_t(raw));
}

template Value::Value(unique_ptr<Obj, std::default_delete<Obj>>);
template Value::Value(unique_ptr<Obj, UnreleasedObj>);

void SerializationContext::traceRoot(ValueVisitor& visitor) const
{
    // Mark every partially-linked object registered during this read: until
    // the deserialized graph is handed to its rooted owner, idToObj (raw
    // pointers) plus in-flight C++ locals can be the ONLY references, and a
    // collection mid-read would sweep them.  The temporary strong Value is
    // benign incRef/decRef churn on structurally held objects.
    for (const Value& v : retained) {
        if (v.isObj()) {
            visitor.visit(v);
        }
    }
    if (link) {
        visitor.visit(link->self);
        for (const Value& dep : link->deps)
            visitor.visit(dep);
    }
}

Value Value::objRef(Obj* o)
{
    if (!o) return nilVal();
    o->incRef();
    Value v;
    v.val = SignBit | QNAN | uint64_t(uintptr_t(o));
    return v;
}

namespace {
inline bool fitsInInt32(int64_t v) {
    return v >= std::numeric_limits<int32_t>::min() && v <= std::numeric_limits<int32_t>::max();
}
}

Value Value::intVal(int64_t i)
{
    if (fitsInInt32(i))
        return Value(static_cast<int32_t>(i));
    return boxedIntVal(i);
}

Value Value::boxedIntVal(int64_t i)
{
    return Value::objVal(newIntObj(i));
}

std::string roxal::to_string(ValueType t)
{
    switch (t) {
    case ValueType::Nil: return "nil"; break;
    case ValueType::Bool: return "bool"; break;
    case ValueType::Byte: return "byte"; break;
    case ValueType::Int: return "int"; break;
    case ValueType::Real: return "real"; break;
    case ValueType::Decimal: return "decimal"; break;
    case ValueType::Enum: return "enum"; break;
    case ValueType::String: return "string"; break;
    case ValueType::Range: return "range"; break;
    case ValueType::Type: return "type"; break;
    case ValueType::List: return "list"; break;
    case ValueType::Dict: return "dict"; break;
    case ValueType::Vector: return "vector"; break;
    case ValueType::Matrix: return "matrix"; break;
    case ValueType::Signal: return "signal"; break;
    case ValueType::Tensor: return "tensor"; break;
    case ValueType::Orient: return "orient"; break;
    case ValueType::Object: return "object"; break;
    case ValueType::Actor: return "actor"; break;
    case ValueType::Module: return "module"; break;
    case ValueType::Event: return "event"; break;
    case ValueType::Function: return "function"; break;
    case ValueType::Closure: return "closure"; break;
    case ValueType::Upvalue: return "upvalue"; break;
    case ValueType::QtObject: return "qt.object"; break;
    case ValueType::JsValue: return "dom.value"; break;
    default:
        throw std::runtime_error("Unhandled type for to_string "+std::to_string(int(t)));
    }
}




//
// Reference type constructors
Value Value::stringVal(const ustring& s)
{
    bool wasInterned = false;
    auto v = Value::objVal(newObjString(s, &wasInterned));
    if (wasInterned) {
        // newObjString called tryIncRef to protect the interned string from
        // being freed before Value's constructor could call incRef.  Now that
        // the Value holds its own strong ref, release the protective one.
        v.asObj()->decRef();
    }
    return v;
}

Value Value::rangeVal()
{
    return Value::objVal(newRangeObj());
}
Value Value::rangeVal(const Value& start, const Value& stop, const Value& step, bool closed)
{
    return Value::objVal(newRangeObj(start, stop, step, closed));
}

Value Value::listVal()
{
    return Value::objVal(newListObj());
}

Value Value::listVal(const Value& r)
{
    #ifdef DEBUG_BUILD
    if (!isRange(r))
        throw std::runtime_error("listVal called with non-range argument");
    #endif
    return Value::objVal(newListObj(asRange(r)));
}

Value Value::listVal(const std::vector<Value>& elts)
{
    return Value::objVal(newListObj(elts));
}

Value Value::listVal(std::vector<uint8_t>&& bytes)
{
    return Value::objVal(newListObj(std::move(bytes)));
}

Value Value::dictVal()
{
    return Value::objVal(newDictObj());
}

Value Value::dictVal(const std::vector<std::pair<Value,Value>>& entries)
{
    return Value::objVal(newDictObj(entries));
}

Value Value::vectorVal()
{
    return Value::objVal(newVectorObj());
}

Value Value::vectorVal(int32_t size)
{
    return Value::objVal(newVectorObj(size));
}

Value Value::vectorVal(const Eigen::VectorXd& values)
{
    return Value::objVal(newVectorObj(values));
}

Value Value::matrixVal()
{
    return Value::objVal(newMatrixObj());
}

Value Value::matrixVal(int32_t rows, int32_t cols)
{
    return Value::objVal(newMatrixObj(rows, cols));
}

Value Value::matrixVal(const Eigen::MatrixXd& values)
{
    return Value::objVal(newMatrixObj(values));
}

Value Value::orientVal()
{
    return Value::objVal(newOrientObj());
}

Value Value::orientVal(const Eigen::Quaterniond& q)
{
    return Value::objVal(newOrientObj(q));
}

Value Value::tensorVal()
{
    return Value::objVal(newTensorObj());
}

Value Value::tensorVal(const std::vector<int64_t>& shape, TensorDType dtype)
{
    return Value::objVal(newTensorObj(shape, dtype));
}

Value Value::tensorVal(const std::vector<int64_t>& shape, const std::vector<double>& data, TensorDType dtype)
{
    return Value::objVal(newTensorObj(shape, data, dtype));
}

Value Value::signalVal(roxal::ptr<df::Signal> s)
{
    return Value::objVal(newSignalObj(s));
}

Value Value::signalRefVal(roxal::ptr<df::Signal> s)
{
    return Value::objVal(newSignalObj(s, /*borrowed=*/true));
}

Value Value::eventVal()
{
    return Value::objVal(newEventTypeObj(toUnicodeString("event")));
}

Value Value::eventInstanceVal(const Value& eventType, std::unordered_map<int32_t, Value> payload)
{
    debug_assert_msg(isEventType(eventType), "Value is an ObjEventType");
    return Value::objVal(newEventInstanceObj(eventType, std::move(payload)));
}

Value Value::libraryVal(void* handle)
{
    return Value::objVal(newLibraryObj(handle));
}

Value Value::foreignPtrVal(void* ptr)
{
    return Value::objVal(newForeignPtrObj(ptr));
}

Value Value::fileVal(roxal::ptr<std::fstream> f, bool binary)
{
    return Value::objVal(newFileObj(f, binary));
}

Value Value::exceptionVal(Value message, Value exType, Value stackTrace, Value detail)
{
    return Value::objVal(newExceptionObj(message, exType, stackTrace, detail));
}

Value Value::functionVal(const ustring& name,
                         const ustring& packageName,
                         const ustring& moduleName,
                         const ustring& sourceName)
{
    return Value::objVal(newFunctionObj(name, packageName, moduleName, sourceName));
}

Value Value::upvalueVal(Value* v)
{
    return Value::objVal(newUpvalueObj(v));
}

Value Value::closureVal(const Value& function)
{
    debug_assert_msg(isFunction(function), "Value is an ObjFunction");
    return Value::objVal(newClosureObj(function));
}

Value Value::futureVal(const std::shared_future<Value>& fv, ptr<type::Type> promisedType)
{
    return Value::objVal(newFutureObj(fv, std::move(promisedType)));
}

Value Value::nativeVal(NativeFn function, void* data,
                           ptr<roxal::type::Type> funcType,
                           std::vector<Value> defaults)
{
    return Value::objVal(newNativeObj(function, data, funcType, defaults));
}

Value Value::typeSpecVal(ValueType t)
{
    return Value::objVal(newTypeSpecObj(t));
}

Value Value::objectTypeVal(const ustring& typeName, bool isActor, bool isInterface, bool isEnumeration)
{
    return Value::objVal(newObjectTypeObj(typeName, isActor, isInterface, isEnumeration));
}

Value Value::moduleTypeVal(const ustring& typeName)
{
    return Value::objVal(newModuleTypeObj(typeName));
}

Value Value::objectInstanceVal(const Value& objectType)
{
    debug_assert_msg(isObjectType(objectType), "Value is an ObjObjectType");
    return Value::objVal(newObjectInstance(objectType));
}

Value Value::actorInstanceVal(const Value& objectType)
{
    debug_assert_msg(isObjectType(objectType), "Value is an ObjObjectType");
    return Value::objVal(newActorInstance(objectType));
}

Value Value::boundMethodVal(const Value& instance, const Value& closure)
{
    debug_assert_msg(isObjectInstance(instance) || isActorInstance(instance), "Value is an ObjObject");
    debug_assert_msg(isClosure(closure) || isOverloadSet(closure),
                     "Value is an ObjClosure or ObjOverloadSet");
    return Value::objVal(newBoundMethodObj(instance, closure));
}

Value Value::boundNativeVal(const Value& instance, NativeFn fn, bool isProc, // ObjBoundNative
                             ptr<roxal::type::Type> funcType,
                             std::vector<Value> defaults,
                             Value declFunction)
{
    return Value::objVal(newBoundNativeObj(instance, fn, isProc, funcType, defaults, declFunction));
}





void Value::box() {
    if (isBoxed() || !isBoxable()) return;
    // allocate value on heap
    Obj* obj;
    if (isBool())
        obj = newBoolObj(asBool()).release();
    else if (isInt())
        obj = newIntObj(asInt()).release();
    else if (isReal())
        obj = newRealObj(asReal()).release();
    else if (isType())
        obj = newTypeObj(asType()).release();
    else
        throw std::runtime_error("Unsupported type for auto-boxing "+typeName());

    obj->incRef();
    val = SignBit | QNAN | uint64_t(uintptr_t(obj));
}


void Value::unbox() {
    if (!isBoxed()) return;

    Obj* obj = asObj();
    ObjPrimitive* pobj = isObjPrimitive(*this) ? asObjPrimitive(*this) : nullptr;

    if (!pobj)
        throw std::runtime_error("Unsupported type for auto-unboxing "+typeName());

    if (pobj->isBool())
        *this = Value(pobj->as.boolean);
    else if (pobj->isInt()) {
        int64_t v = pobj->as.integer;
        if (fitsInInt32(v))
            *this = Value(static_cast<int32_t>(v));
        else
            return; // keep boxed for out-of-range values
    }
    else if (pobj->isReal())
        *this = Value(pobj->as.real);
    else if (pobj->isType())
        *this = Value(pobj->as.btype);
    else
        throw std::runtime_error("Unsupported type for auto-unboxing "+typeName());

    obj->decRef();
}


void roxal::Value::incRefObj()
{
    #ifdef DEBUG_BUILD
    if (!isObj() && !isBoxable())
        throw std::runtime_error("Can't incRef non-object type "+typeName());
    #endif
    asObj()->incRef();
}

void roxal::Value::decRefObj()
{
    #ifdef DEBUG_BUILD
    if (!isObj() && !isBoxable())
        throw std::runtime_error("Can't decRef non-object type "+typeName());
    #endif
    asObj()->decRef();
}

void roxal::Value::incWeakObj()
{
    #ifdef DEBUG_BUILD
    if (!isObj() && !isBoxable())
        throw std::runtime_error("Can't incWeak non-object type "+typeName());
    #endif
    asControl()->weak.fetch_add(1,std::memory_order_relaxed);
}

void roxal::Value::decWeakObj()
{
    #ifdef DEBUG_BUILD
    if (!isObj() && !isBoxable())
        throw std::runtime_error("Can't decWeak non-object type "+typeName());
    #endif
    if (asControl()->weak.fetch_sub(1, refReleaseOrder) == 1) {
        std::atomic_thread_fence(std::memory_order_acquire);
        delete[] reinterpret_cast<char*>(asControl());
    }
}



bool Value::asBool(bool strict) const
{
    if (isFuture(*this))
        return asFuture(*this)->asValue().asBool(strict);
    if (isSignal(*this))
        return asSignal(*this)->signal->lastValue().asBool(strict);
    if (isBoxed() && isObjPrimitive(*this)) {
        auto pobj = asObjPrimitive(*this);
        if (pobj->isBool())
            return pobj->as.boolean;
        if (pobj->isInt()) {
            if (strict)
                throw std::invalid_argument("unable to convert int to bool in strict mode");
            return pobj->as.integer != 0;
        }
    }
    Value unboxed;
    const Value* v { this };
    if (isBoxed()) {
        unboxed = *this;
        unboxed.unbox();
        v = &unboxed;
    }

    if (!v->isObj()) {
        if (v->isNil())
            throw std::invalid_argument("unable to convert nil to bool");
        switch (v->type()) {
        case ValueType::Bool:
            return v->val == (QNAN | TagTrue);
        case ValueType::Byte:
            if (!strict)
                return v->asByte(false) != 0;
            throw std::invalid_argument("unable to convert byte to bool in strict mode");
        case ValueType::Int:
            if (!strict)
                return v->asInt(false) != 0;
            throw std::invalid_argument("unable to convert int to bool in strict mode");
        case ValueType::Real:
            if (!strict)
                return v->asReal(false) != 0.0;
            throw std::invalid_argument("unable to convert real to bool in strict mode");
        case ValueType::Decimal:
            throw std::runtime_error("decimal unimplemented");
        default: ;
        }
    }
    else {
        if (isString(*v) && !strict) {
            auto str { toUTF8StdString(asStringObj(*v)->s) };
            // TODO: warn if the string contains "false", since it'll evaluate to true but that may not be the intent
            //  (make such warnings suppressable per-instance)
            return !str.empty();
        }
        else if (v->isBoxed()) {
            // boxed primitive handled above after unboxing
        }
        else if (v->asObj()->type == ObjType::Bool) {
            return asObjPrimitive(*v)->as.boolean;
        }
        else if (isObjectInstance(*v) || isActorInstance(*v)) {
            throw std::invalid_argument("unable to convert object to bool");
        }
    }
    return false;
}



uint8_t Value::asByte(bool strict) const
{
    if (isFuture(*this))
        return asFuture(*this)->asValue().asByte(strict);
    if (isSignal(*this))
        return asSignal(*this)->signal->lastValue().asByte(strict);
    if (isBoxed() && isObjPrimitive(*this) && asObjPrimitive(*this)->isInt()) {
        if (strict)
            throw std::invalid_argument("unable to convert int to byte in strict mode");
        return static_cast<uint8_t>(asObjPrimitive(*this)->as.integer);
    }
    Value unboxed;
    Value const* v { this };
    if (isBoxed()) {
        unboxed = *this;
        unboxed.unbox();
        v = &unboxed;
    }

    if (!v->isObj()) {
        if (v->isNil())
            throw std::invalid_argument("unable to convert nil to byte");
        switch (v->type()) {
        case ValueType::Byte:
            return uint8_t(v->val & 0xff);
        case ValueType::Int:
            if (!strict) {
                uint64_t i { v->val & ~(QNAN | TypeTag) };
                return uint8_t(*reinterpret_cast<int32_t*>(&i));
            }
            throw std::invalid_argument("unable to convert int to byte in strict mode");
        case ValueType::Real:
            if (!strict) {
                uint64_t bits = v->val.load();
                double d = *reinterpret_cast<double*>(&bits);
                return uint8_t(int32_t(d));
            }
            throw std::invalid_argument("unable to convert real to byte in strict mode");
        case ValueType::Bool:
            return (v->val == (QNAN | TagTrue)) ? 1 : 0;
        case ValueType::Decimal:
            throw std::runtime_error("decimal unimplemented");
        default: ;
        }
    } else {
        if (isString(*v) && !strict) {
            try {
                auto str { toUTF8StdString(asStringObj(*v)->s) };
                if ((str.size() > 2) && (str[0] == '0')) {
                    if (str[1] == 'x' || str[1]=='X')
                        return std::stoi(str.substr(2),nullptr,16);
                    else if (str[1] == 'b' || str[1]=='B')
                        return std::stoi(str.substr(2),nullptr,2);
                    else if (str[1] == 'o' || str[1]=='O')
                        return std::stoi(str.substr(2),nullptr,8);
                }
                return std::stoi(str,nullptr,10);
            } catch(...) { return 0; }
        }
        else if (isObjectInstance(*v) || isActorInstance(*v)) {
            throw std::invalid_argument("unable to convert object to byte");
        }
    }
    if (strict)
        throw std::invalid_argument("unable to convert " + to_string(v->type()) + " to byte in strict mode");
    return 0;
}


int64_t Value::asInt(bool strict) const
{
    if (isFuture(*this))
        return asFuture(*this)->asValue().asInt(strict);
    if (isSignal(*this))
        return asSignal(*this)->signal->lastValue().asInt(strict);
    Value unboxed;
    Value const* v { this };
    if (isBoxed()) {
        if (isObjPrimitive(*this) && asObjPrimitive(*this)->isInt())
            return asObjPrimitive(*this)->as.integer;
        unboxed = *this;
        unboxed.unbox();
        v = &unboxed;
    }

    if (!v->isObj()) {
        if (v->isNil())
            throw std::invalid_argument("unable to convert nil to int");
        switch (v->type()) {
        case ValueType::Enum: return int32_t(asEnum());
        case ValueType::Byte: return int32_t(uint8_t(v->val & 0xff));
        case ValueType::Int: {
            uint64_t i {v->val & ~(QNAN | TypeTag)} ;
            return *reinterpret_cast<int32_t*>(&i);
        }
        case ValueType::Real:
            if (!strict) {
                uint64_t bits = v->val.load();
                double d = *reinterpret_cast<double*>(&bits);
                return static_cast<int64_t>(d);
            }
            throw std::invalid_argument("unable to convert real to int in strict mode");
        case ValueType::Bool: return (v->val == (QNAN | TagTrue)) ? 1 : 0;
        case ValueType::Decimal: throw std::runtime_error("decimal unimplemented");
        default: ;
        }
    } else {
        if (isString(*v) && !strict) {
            try {
                auto str { toUTF8StdString(asStringObj(*v)->s) };
                if ((str.size() > 2) && (str[0] == '0')) {
                    if (str[1] == 'x' || str[1]=='X')
                        return std::stoll(str.substr(2),nullptr,16);
                    else if (str[1] == 'b' || str[1]=='B')
                        return std::stoll(str.substr(2),nullptr,2);
                    else if (str[1] == 'o' || str[1]=='O')
                        return std::stoll(str.substr(2),nullptr,8);
                }
                return std::stoll(str,nullptr,10);
            } catch(...) { return 0; }
        }
        else if (isObjectInstance(*v) || isActorInstance(*v)) {
            throw std::invalid_argument("unable to convert object to int");
        }
    }
    if (strict)
        throw std::invalid_argument("unable to convert " + to_string(v->type()) + " to int in strict mode");
    return 0;
}


int16_t Value::asEnum() const
{
    // TODO: handle boxed enum value
    if (isEnum())
        return int16_t(val & 0xffff);
    return 0;
}


double Value::asReal(bool strict) const
{
    if (isFuture(*this))
        return asFuture(*this)->asValue().asReal(strict);
    if (isSignal(*this))
        return asSignal(*this)->signal->lastValue().asReal(strict);
    if (isBoxed() && isObjPrimitive(*this)) {
        auto pobj = asObjPrimitive(*this);
        if (pobj->isReal())
            return pobj->as.real;
        if (pobj->isInt())
            return static_cast<double>(pobj->as.integer);
    }
    Value unboxed;
    Value const* v { this };
    if (isBoxed()) {
        unboxed = *this;
        unboxed.unbox();
        v = &unboxed;
    }

    if (!v->isObj()) {
        if (v->isNil())
            throw std::invalid_argument("unable to convert nil to real");
        switch (v->type()) {
        case ValueType::Real:
            {
                uint64_t bits = v->val.load();
                return *reinterpret_cast<double*>(&bits);
            }
        case ValueType::Int: {
                uint64_t i { v->val & ~(QNAN | TypeTag) };
                return double(*reinterpret_cast<int32_t*>(&i)); }
        case ValueType::Byte:
                return double(uint8_t(v->val & 0xff));
        case ValueType::Bool: return (v->val == (QNAN | TagTrue)) ? 1.0 : 0.0;
        case ValueType::Decimal: throw std::runtime_error("decimal unimplemented");
        default: ;
        }
    }
    else {
        if (isString(*v) && !strict) {
            try {
                auto str { toUTF8StdString(asStringObj(*v)->s) };
                return std::stod(str);
            } catch(...) { return 0.0; }
        }
        else if (isObjectInstance(*v) || isActorInstance(*v)) {
            throw std::invalid_argument("unable to convert object to real");
        }
    }
    if (strict)
        throw std::invalid_argument("unable to convert " + to_string(v->type()) + " to real in strict mode");
    return 0.0;
}



ValueType Value::asType(bool strict) const
{
    if (!isBoxed()) {
        if (type()==ValueType::Type) {
            uint64_t t {val & ~(QNAN | TypeTag)};
            return ValueType(*reinterpret_cast<uint64_t*>(&t));
        }
    }
    else {
        if (asObj()->type==ObjType::Type)
            return asObjPrimitive(*this)->as.btype;
    }
    return ValueType::Nil;
}



ValueType Value::type() const {
    // FIXME: For efficiency, the enum values between ValueType and ObjType should be synchronized
    // and the Value::type() made efficient by returning a cast from ObjType -> ValueType for all
    // object cases to avoid a cascade of is*() checks for every single type.
    if (isObj()) {
        // A weak reference whose target has been collected dereferences to
        // null -- report Nil instead of crashing (e.g. assigning over a
        // variable that holds a dead weak ref reaches type() via
        // VariablesMap::MonitoredValue::assign).
        Obj* obj = asObj();
        return obj ? obj->valueType() : ValueType::Nil;
    }
    return isNil() ? ValueType::Nil
                    : (isBool() ? ValueType::Bool
                                : (isByte() ? ValueType::Byte
                                            : (isInt() ? ValueType::Int
                                                       : (isReal() ? ValueType::Real
                                                                   : ValueType((val & TypeTag) >> TypeTagOffset) ) ) ) );
}


std::string Value::typeName() const
{
    if (isNil())
        return "nil";
    else if (isBool())
        return "bool";
    else if (isInt())
        return "int";
    else if (isReal())
        return "real";
    else if (isEnum())
        return "enum";
    else if (isType())
        return "type";

    if (isBoxed()) {
        auto pobj = asObjPrimitive(*this);
        if (pobj->isBool())
            return "bool";
        else if (pobj->isInt())
            return "int";
        else if (pobj->isReal())
            return "real";
        else if (pobj->isType())
            return "type";
        else
            return "unknown";
    }
    else if (isObj()) {
        if (isObjectInstance(*this))
            return toUTF8StdString(asObjectType(asObjectInstance(*this)->instanceType)->name);
        if (isActorInstance(*this))
            return toUTF8StdString(asObjectType(asActorInstance(*this)->instanceType)->name);
        if (isObjectType(*this))
            return toUTF8StdString(asObjectType(*this)->name);
        return to_string(type());
    }
    return "unknown";
}



bool Value::equals(const Value& rhs, bool strict) const
{
    // TODO: handle unboxing

    // Handle nil cases
    if (isNil())
        return rhs.isNil();
    if (rhs.isNil())
        return isNil();

    // Fast path for same primitive types
    if (isBool())
        return rhs.isBool() && asBool() == rhs.asBool();
    else if (type() == ValueType::Int && rhs.type() == ValueType::Int)
        return asInt() == rhs.asInt();
    else if (type() == ValueType::Real && rhs.type() == ValueType::Real)
        return asReal() == rhs.asReal();
    else if (isType())
        return rhs.isType() && asType() == rhs.asType();
    else if (isEnum())
        return rhs.isEnum() && (enumTypeId() == rhs.enumTypeId()) && (asEnum() == rhs.asEnum());
    else if (isString(*this))
        return objsEqual(*this, rhs); // compares strings intelligently (e.g. using immutability & hash)

    // Mixed numeric comparisons -- only when BOTH sides are numbers (byte, int,
    // real; inline or heap-boxed: isNumber() goes through type(), which sees
    // through the box).  A number compared with anything else -- a string, a
    // bool, a list -- falls through to the different-kinds result below and is
    // simply unequal, in either mode: equality never converts across kinds (the
    // non-strict string->number parsing happens at conversion sites, not in
    // operators, matching '<' and '+').  An "either side" test here sent such
    // pairs into asInt()/asReal(), which threw -- breaking '5 == "x"' and, via
    // the change check in MonitoredValue::assign, any module variable or member
    // that went from holding a number to holding something else.
    else if (isNumber() && rhs.isNumber()) {
        ValueType compType(binaryOpType(*this, rhs));
        switch(compType) {
            case ValueType::Int:  return asInt() == rhs.asInt();
            case ValueType::Real: return asReal() == rhs.asReal();
            default: throw std::runtime_error("unimplemented mixed numeric equality for types " + typeName() + " and " + rhs.typeName());
        }
    }
    // Vector comparisons
    else if (isVector(*this) && isVector(rhs)) {
        if (asObj() == rhs.asObj())
            return true;
        // Deep equality for vectors - compare elements
        return asVector(*this)->equals(asVector(rhs));
    }
    else if (isVector(*this) && isList(rhs)) {
        // Vector compared to list - auto-conversion based on strict mode
        ObjList* rhsList = asList(rhs);
        if (strict && rhsList->length() > 1) {
            // In strict mode, only allow 0 or 1 element lists (due to [] and [1] ambiguity)
            return false;
        }

        // Check if all elements are numeric
        bool allNumeric = true;
        for (int i = 0; i < rhsList->length(); i++) {
            if (!rhsList->getElement(i).isNumber()) {
                allNumeric = false;
                break;
            }
        }

        if (allNumeric && rhsList->length() <= 1) {
            // For 0-1 element lists, do manual comparison (both strict and non-strict)
            ObjVector* lhsVec = asVector(*this);
            if (lhsVec->length() != rhsList->length())
                return false;
            for (int i = 0; i < rhsList->length(); i++) {
                if (std::abs(lhsVec->vec()[i] - rhsList->getElement(i).asReal()) > 1e-15)
                    return false;
            }
            return true;
        }
        return false;
    }
    else if (isList(*this) && isVector(rhs)) {
        // List compared to vector - symmetric case
        return rhs.equals(*this, strict);
    }
    // Matrix comparisons
    else if (isMatrix(*this) && isMatrix(rhs)) {
        if (asObj() == rhs.asObj())
            return true;
        // Deep equality for matrices - compare elements
        return asMatrix(*this)->equals(asMatrix(rhs));
    }
    else if (isMatrix(*this) && isList(rhs)) {
        // Matrix compared to list - auto-conversion based on strict mode
        ObjList* rhsList = asList(rhs);
        if (strict && rhsList->length() > 1) {
            // In strict mode, only allow 0 or 1 element lists (due to [] and [1] ambiguity)
            return false;
        }

        // Check if all elements are numeric
        bool allNumeric = true;
        for (int i = 0; i < rhsList->length(); i++) {
            if (!rhsList->getElement(i).isNumber()) {
                allNumeric = false;
                break;
            }
        }

        if (allNumeric) {
            // In non-strict mode, try to convert list to matrix using construct()
            if (!strict && rhsList->length() > 1) {
                try {
                    std::vector<Value> args{rhs};
                    Value convertedMatrix = construct(ValueType::Matrix, args.begin(), args.end());
                    return asMatrix(*this)->equals(asMatrix(convertedMatrix));
                } catch (...) {
                    return false;
                }
            } else {
                // For 0-1 element lists, do manual comparison (both strict and non-strict)
                ObjMatrix* lhsMat = asMatrix(*this);
                int expectedSize = rhsList->length();
                if (expectedSize == 0) {
                    return (lhsMat->rows() == 0 && lhsMat->cols() == 0);
                } else if (expectedSize == 1) {
                    return (lhsMat->rows() == 1 && lhsMat->cols() == 1 &&
                            std::abs(lhsMat->mat()(0,0) - rhsList->getElement(0).asReal()) <= 1e-15);
                }
            }
        }
        return false;
    }
    else if (isList(*this) && isMatrix(rhs)) {
        // List compared to matrix - symmetric case
        return rhs.equals(*this, strict);
    }
    // Tensor comparisons
    else if (isTensor(*this) && isTensor(rhs)) {
        if (asObj() == rhs.asObj())
            return true;
        return asTensor(*this)->equals(asTensor(rhs));
    }
    // Orient comparisons
    else if (isOrient(*this) && isOrient(rhs)) {
        if (asObj() == rhs.asObj())
            return true;
        return asOrient(*this)->equals(asOrient(rhs));
    }
    else if (isList(*this) && isList(rhs)) {
        return asList(*this)->equals(asList(rhs));
    }
    else if (isDict(*this) && isDict(rhs)) {
        return asDict(*this)->equals(asDict(rhs));
    }
    else if (isRange(*this) && isRange(rhs)) {
        if (asObj() == rhs.asObj())
            return true;
        auto r1 = asRange(*this);
        auto r2 = asRange(rhs);
        return r1->start.equals(r2->start, strict) &&
               r1->stop.equals(r2->stop, strict) &&
               r1->step.equals(r2->step, strict) &&
               r1->closed == r2->closed;
    }
    else if (referenceSemantics() || rhs.referenceSemantics()) {
        if (!(referenceSemantics() && rhs.referenceSemantics()))
            return false;
        if (!isObj() || !rhs.isObj())
            return false;
        if (!isAlive() || !rhs.isAlive())
            return false;
        return asObj() == rhs.asObj(); // identity (by ptr/address)
    }
    return false;
}

bool Value::is(const Value& rhs, bool strict) const
{
    if (isTypeSpec(*this)) {
        if (isTypeSpec(rhs)) {
            if (asTypeSpec(*this) == asTypeSpec(rhs)) return true;
            // Type-on-type subtype check: ChildType is ParentType, or
            // Implementer is Interface (covers extends + implements).
            if (isObjectType(*this) && isObjectType(rhs))
                return isSubtypeOf(asObjectType(*this), asObjectType(rhs));
            return false;
        }
        if (rhs.isType())
            return asTypeSpec(*this)->typeValue == rhs.asType();
    }
    else if (isType() && isTypeSpec(rhs)) {
        return asType() == asTypeSpec(rhs)->typeValue;
    }
    if (isTypeSpec(rhs)) {
        ObjTypeSpec* ts = asTypeSpec(rhs);
        switch (ts->typeValue) {
            case ValueType::Object:
                if (isObjectInstance(*this))
                    return isSubtypeOf(asObjectType(asObjectInstance(*this)->instanceType),
                                       static_cast<ObjObjectType*>(ts));
                if (isException(*this) && isObjectType(rhs)) {
                    ObjException* ex = asException(*this);
                    if (isTypeSpec(ex->exType))
                        return isSubtypeOf(asObjectType(ex->exType), asObjectType(rhs));
                }
                break;
            case ValueType::Actor:
                if (isActorInstance(*this))
                    return isSubtypeOf(asObjectType(asActorInstance(*this)->instanceType),
                                       static_cast<ObjObjectType*>(ts));
                break;
            default:
                return type() == ts->typeValue;
        }
        return false;
    }
    else if (rhs.isType()) {
        if (isType())
            return asType() == rhs.asType();
        if (isTypeSpec(*this))
            return asTypeSpec(*this)->typeValue == rhs.asType();
        return type() == rhs.asType();
    }
    else if (referenceSemantics() || rhs.referenceSemantics()) { // reference value identity
        if (!(referenceSemantics() && rhs.referenceSemantics()))
            return false;
        return isObj() && rhs.isObj() && (asObj() == rhs.asObj()); // same ptr/address
    }

    // assume builtin value types, use equality
    return equals(rhs, strict);
}

bool Value::operator==(const Value& rhs) const
{
    return equals(rhs, false); // Default to non-strict mode
}

size_t Value::hash() const {
    if (isBoxed() && isObjPrimitive(*this)) {
        auto p = asObjPrimitive(*this);
        switch (p->type) {
            case ObjType::Bool:
                return std::hash<bool>{}(p->as.boolean);
            case ObjType::Int:
                return std::hash<int64_t>{}(p->as.integer);
            case ObjType::Real: {
                uint64_t bits = 0;
                static_assert(sizeof(bits) == sizeof(double), "double size unexpected");
                std::memcpy(&bits, &p->as.real, sizeof(bits));
                return std::hash<uint64_t>{}(bits);
            }
            case ObjType::Type:
                return std::hash<int>{}(static_cast<int>(p->as.btype));
            default:
                break;
        }
    }
    // On 32-bit targets (wasm32) size_t is too narrow for the NaN-boxed
    // representation.  Fold the high half in rather than truncating: the type
    // tag lives in the high bits, so a plain truncation would make every
    // differently-typed value sharing a payload hash identically.  Folding
    // keeps the hash contract (equal values hash equal) and retains tag
    // entropy.  On 64-bit this is the identity it always was.
    const uint64_t v = val.load();
    if constexpr (sizeof(size_t) >= sizeof(uint64_t))
        return size_t(v);
    else
        return size_t(v ^ (v >> 32));
}


// deep copy if reference type, preserving object graph structure
Value Value::clone(ptr<CloneContext> ctx) const
{
    if (isPrimitive()) // value type
        return *this;
    else if (isObj())
        return Value(asObj()->clone(ctx));

    throw std::runtime_error("unhandled clone()");
}

Value Value::weakRef() const
{
    if (!isObj())
        return *this; // primitives just copy
    Value v;
    ObjControl* c = asObj()->control;
    v.val = SignBit | QNAN | WeakMask | uint64_t(uintptr_t(c));
    v.incWeakObj();
    return v;
}

Value Value::strongRef() const
{
    if (!isWeak())
        return *this;

    ObjControl* c = asControl();
    Obj* obj = c->obj.load(std::memory_order_acquire);
    if (!obj)
        return nilVal();

    // Atomically try to increment strong count. This avoids the TOCTOU race
    // where isAlive() returns true but by the time we call incRef(), another
    // thread has already decremented strong to 0 and freed the object.
    // Our weak reference keeps the control block (and object memory) alive,
    // so accessing obj->control->strong is safe even after the destructor runs.
    if (!obj->tryIncRef())
        return nilVal();

    // A successful increment proves the object escaped REFCOUNT death (the
    // CAS reads the latest count, and that path only nulls obj after strong
    // hits zero) -- but NOT the GC sweep, which retires cyclic garbage with
    // strong still > 0. Re-check the death flag after securing the count.
    // The undo decRef is safe against double-routing: the killing path set
    // control->collecting before nulling obj.
    if (c->obj.load(std::memory_order_acquire) == nullptr) {
        obj->decRef();
        return nilVal();
    }

    Value v;
    v.val = SignBit | QNAN | uint64_t(uintptr_t(obj));
    return v;
}

Value Value::constRef() const
{
    if (!isObj())
        return *this; // primitives are already immutable
    if (isConst())
        return *this; // already const
    // A signal is never const: it exists to change over time, and whether
    // it can be written is the signal's own business (only an undriven
    // source can be set or wired).  Transitive const stops here, so every
    // signal operation works through a const dict, object or parameter.
    if (isSignal(*this))
        return *this;
    // Copy first, so the copy acquires whichever counter this value holds
    // (strong, or weak for a weak reference), then flip the const bit on the
    // copy: the bit does not take part in reference counting. Building the
    // copy from raw bits and calling incRefObj() unconditionally used to
    // take a STRONG count on a WEAK value, whose release then gave back a
    // WEAK count -- one strong leaked and one weak stolen per call, until a
    // module type read by a dataflow node was freed under live references.
    Value v(*this);
    v.val.store(v.val.load(std::memory_order_relaxed) | ConstMask, std::memory_order_release);
    return v;
}

Value Value::mutableRef() const
{
    // isConst() only inspects bit 48, which belongs to the payload of a
    // primitive (a double's mantissa, a tag), so it is only meaningful on
    // an object value.
    if (!isObj())
        return *this;
    if (!isConst())
        return *this;
    Value v(*this);
    v.val.store(v.val.load(std::memory_order_relaxed) & ~ConstMask, std::memory_order_release);
    return v;
}

static type::BuiltinType valueTypeToBuiltin(ValueType t)
{
    using namespace type;
    switch (t) {
        case ValueType::Nil:     return BuiltinType::Nil;
        case ValueType::Bool:    return BuiltinType::Bool;
        case ValueType::Byte:    return BuiltinType::Byte;
        case ValueType::Int:     return BuiltinType::Int;
        case ValueType::Real:    return BuiltinType::Real;
        case ValueType::Decimal: return BuiltinType::Decimal;
        case ValueType::String:  return BuiltinType::String;
        case ValueType::Range:   return BuiltinType::Range;
        case ValueType::Enum:    return BuiltinType::Enum;
        case ValueType::List:    return BuiltinType::List;
        case ValueType::Dict:    return BuiltinType::Dict;
        case ValueType::Vector:  return BuiltinType::Vector;
        case ValueType::Matrix:  return BuiltinType::Matrix;
        case ValueType::Signal:  return BuiltinType::Signal;
        case ValueType::Event:   return BuiltinType::Event;
        case ValueType::Function:
        case ValueType::Closure: return BuiltinType::Func;
        case ValueType::Upvalue: return BuiltinType::Object;
        case ValueType::Tensor:  return BuiltinType::Tensor;
        case ValueType::Orient:  return BuiltinType::Orient;
        case ValueType::Object:  return BuiltinType::Object;
        case ValueType::Actor:   return BuiltinType::Actor;
        case ValueType::Type:    return BuiltinType::Type;
        default:                 return BuiltinType::Nil;
    }
}

bool roxal::convertibleTo(ValueType from, ValueType to, bool strict)
{
    return type::convertibleTo(valueTypeToBuiltin(from),
                               valueTypeToBuiltin(to), strict);
}

bool Value::convertibleTo(ValueType to, bool strict) const
{
    return roxal::convertibleTo(type(), to, strict);
}

std::vector<std::tuple<std::string,bool,std::string>> roxal::testConversions()
{
    auto testConvertible = []() -> bool {
        using VT = ValueType;
        bool ok = true;
        ok = ok && convertibleTo(VT::Int, VT::Real, true);
        ok = ok && !convertibleTo(VT::Int, VT::Bool, true);
        ok = ok && convertibleTo(VT::String, VT::Int, false);
        ok = ok && !convertibleTo(VT::String, VT::Int, true);
        ok = ok && convertibleTo(VT::Range, VT::List, false);
        ok = ok && !convertibleTo(VT::Range, VT::List, true);
        return ok;
    };

    std::vector<std::tuple<std::string,bool,std::string>> results;
    try {
        bool pass = testConvertible();
        results.push_back({"convertibleTo", pass, pass ? "ok" : "failed"});
    } catch (std::exception& e) {
        results.push_back({"convertibleTo", false, std::string("exception: ")+e.what()});
    }
    return results;
}

std::vector<std::tuple<std::string,bool,std::string>> roxal::testValueSerialization()
{
    using Result = std::tuple<std::string,bool,std::string>;
    std::vector<Result> results;

    auto roundTrip = [&results](const std::string& name, const Value& v)
    {
        try {
            std::stringstream ss(std::ios::in | std::ios::out | std::ios::binary);
            ptr<SerializationContext> ctx = make_ptr<SerializationContext>();
            writeValue(ss, v, ctx);
            ss.seekg(0);
            Value read = readValue(ss, ctx);
            bool pass = false;

            if (isRange(v) && isRange(read)) {
                auto r1 = asRange(v); auto r2 = asRange(read);
                pass = r1->start.equals(r2->start, true) &&
                       r1->stop.equals(r2->stop, true) &&
                       r1->step.equals(r2->step, true) &&
                       r1->closed == r2->closed;
            }
            else if (isList(v) && isList(read)) {
                auto l1 = asList(v); auto l2 = asList(read);
                pass = l1->length() == l2->length();
                if (pass) {
                    for(int i=0;i<l1->length();i++)
                        if(!l1->getElement(i).equals(l2->getElement(i), true)) { pass=false; break; }
                }
            }
            else if (isDict(v) && isDict(read)) {
                auto d1 = asDict(v); auto d2 = asDict(read);
                auto items1 = d1->items();
                auto items2 = d2->items();
                pass = items1.size() == items2.size();
                if(pass) {
                    for(size_t i=0;i<items1.size();i++) {
                        if(!items1[i].first.equals(items2[i].first, true) ||
                           !items1[i].second.equals(items2[i].second, true)) { pass=false; break; }
                    }
                }
            }
            else if (isObjPrimitive(v) && isObjPrimitive(read)) {
                auto p1 = asObjPrimitive(v); auto p2 = asObjPrimitive(read);
                pass = p1->type == p2->type;
                if(pass) {
                    switch(p1->type) {
                        case ObjType::Bool:   pass = p1->as.boolean == p2->as.boolean; break;
                        case ObjType::Int:    pass = p1->as.integer == p2->as.integer; break;
                        case ObjType::Real:   pass = std::abs(p1->as.real - p2->as.real) < 1e-15; break;
                        case ObjType::Type:   pass = p1->as.btype == p2->as.btype; break;
                        default: pass = false; break;
                    }
                }
            }
            else {
                pass = v.equals(read, true);
            }

            results.push_back({name, pass, pass ? "ok" : std::string("got ") + toString(read)});
        } catch (std::exception& e) {
            results.push_back({name, false, std::string("exception: ") + e.what()});
        }
    };

    roundTrip("bool_true", Value::boolVal(true));
    roundTrip("byte_val", Value::byteVal(123));
    roundTrip("int_val", Value::intVal(-42));
    roundTrip("real_val", Value::realVal(3.5));
    roundTrip("string_val", Value::stringVal(ustring("hello")));
    roundTrip("range_val", Value::rangeVal(Value::intVal(1), Value::intVal(3), Value::intVal(1), false));

    Value lst { Value::listVal() };
    asList(lst)->append(Value::intVal(1));
    asList(lst)->append(Value::intVal(2));
    roundTrip("list_val", lst);

    // Packed byte list: round-trips by value and stays packed on read.
    {
        std::vector<uint8_t> raw{5, 255, 0, 128};
        Value pv = Value::listVal(std::move(raw));
        roundTrip("packed_list", pv);
        try {
            std::stringstream ss(std::ios::in|std::ios::out|std::ios::binary);
            ptr<SerializationContext> ctx = make_ptr<SerializationContext>();
            writeValue(ss, pv, ctx);
            ss.seekg(0);
            Value read = readValue(ss, ctx);
            bool pass = isList(read) && asList(read)->isPackedBytes()
                     && asList(read)->length() == 4;
            results.push_back({"packed_list_repr", pass, pass ? "ok" : "not packed"});
        } catch(std::exception& e) {
            results.push_back({"packed_list_repr", false, std::string("exception: ")+e.what()});
        }
    }

    // Boxed list wire format (u32 count without the packed high-bit marker):
    // an all-byte boxed stream must decode and re-pack on read.
    {
        try {
            std::stringstream ss(std::ios::in|std::ios::out|std::ios::binary);
            uint32_t len = 3;
            ss.write(reinterpret_cast<char*>(&len), 4);
            ptr<SerializationContext> ctx = make_ptr<SerializationContext>();
            writeValue(ss, Value::byteVal(10), ctx);
            writeValue(ss, Value::byteVal(20), ctx);
            writeValue(ss, Value::byteVal(30), ctx);
            ss.seekg(0);
            Value lv = Value::listVal();
            asList(lv)->read(ss, ctx);
            bool pass = asList(lv)->isPackedBytes()
                     && asList(lv)->length() == 3
                     && asList(lv)->getElement(0).equals(Value::byteVal(10), true)
                     && asList(lv)->getElement(2).equals(Value::byteVal(30), true);
            results.push_back({"boxed_list_repacks", pass, pass ? "ok" : "mismatch"});
        } catch(std::exception& e) {
            results.push_back({"boxed_list_repacks", false, std::string("exception: ")+e.what()});
        }
    }

    Value d = { Value::dictVal() };
    asDict(d)->store(Value::intVal(1), Value::intVal(2));
    roundTrip("dict_val", d);

    Value vec { Value::vectorVal(2) };
    asVector(vec)->vecMut()[0] = 1.0;
    asVector(vec)->vecMut()[1] = 2.0;
    roundTrip("vector_val", vec);

    Eigen::MatrixXd mat(1,2);
    mat(0,0) = 1.0; mat(0,1) = 2.0;
    roundTrip("matrix_val", Value::matrixVal(mat));

    Value boxedBool { Value::boolVal(true) };
    boxedBool.box();
    roundTrip("boxed_bool", boxedBool);
    Value boxedInt { Value::intVal(-7) };
    boxedInt.box();
    roundTrip("boxed_int", boxedInt);
    Value boxedReal { Value::realVal(1.25) };
    boxedReal.box();
    roundTrip("boxed_real", boxedReal);

    // simple chunk round trip
    {
        try {
            Chunk ch(toUnicodeString("pkg"), toUnicodeString("mod"), toUnicodeString("src"));
            ch.write(OpCode::ConstNil,0,0);
            ch.write(OpCode::Return,0,0);
            std::stringstream ss(std::ios::in|std::ios::out|std::ios::binary);
            ch.serialize(ss);
            ss.seekg(0);
            Chunk ch2(toUnicodeString(""),toUnicodeString(""),toUnicodeString(""));
            ch2.deserialize(ss);
            bool pass = (ch.code == ch2.code) && (ch.constants.size()==ch2.constants.size());
            if(pass) {
                for(size_t i=0;i<ch.constants.size();i++)
                    if(!ch.constants[i].equals(ch2.constants[i],true)) { pass=false; break; }
            }
            results.push_back({"chunk_round", pass, pass?"ok":"mismatch"});
        } catch(std::exception& e) {
            results.push_back({"chunk_round", false, std::string("exception: ")+e.what()});
        }
    }

    // function round trip
    {
        try {
            Value fn { Value::functionVal(toUnicodeString("fn"), toUnicodeString("pkg"), toUnicodeString("mod"), toUnicodeString("src"))};
            asFunction(fn)->arity = 0;
            asFunction(fn)->upvalueCount = 0;
            asFunction(fn)->strict=false;
            asFunction(fn)->fnType=FunctionType::Function;
            asFunction(fn)->chunk->write(OpCode::ConstNil,0,0);
            asFunction(fn)->chunk->write(OpCode::Return,0,0);
            std::stringstream ss(std::ios::in|std::ios::out|std::ios::binary);
            asFunction(fn)->write(ss);
            ss.seekg(0);
            Value fn2 { Value::functionVal(toUnicodeString(""), toUnicodeString(""), toUnicodeString(""), toUnicodeString(""))};
            asFunction(fn2)->read(ss);
            bool pass =    asFunction(fn)->name == asFunction(fn2)->name
                        && asFunction(fn)->arity== asFunction(fn2)->arity
                        && asFunction(fn)->upvalueCount==asFunction(fn2)->upvalueCount
                        && asFunction(fn)->chunk->code==asFunction(fn2)->chunk->code;
            results.push_back({"function_round", pass, pass?"ok":"mismatch"});
        } catch(std::exception& e) {
            results.push_back({"function_round", false, std::string("exception: ")+e.what()});
        }
    }

    // closure round trip
    {
        try {
            Value fn { Value::functionVal(toUnicodeString("cl"), toUnicodeString("pkg"), toUnicodeString("mod"), toUnicodeString("src")) };
            ObjFunction* fnObj = asFunction(fn);
            fnObj->arity = 0; fnObj->upvalueCount = 1;
            fnObj->chunk->write(OpCode::ConstNil,0,0);
            fnObj->chunk->write(OpCode::Return,0,0);
            Value cl { Value::closureVal(fn) };
            ObjClosure* clObj = asClosure(cl);
            Value local = Value::intVal(3);
            clObj->upvalues[0] = Value::upvalueVal(&local);
            std::stringstream ss(std::ios::in|std::ios::out|std::ios::binary);
            clObj->write(ss);
            ss.seekg(0);
            Value cl2 { Value::closureVal(fn) };
            ObjClosure* clObj2 = asClosure(cl2);
            clObj2->function = Value::nilVal();
            clObj2->read(ss);
            bool pass = asFunction(clObj2->function)->name == asFunction(clObj->function)->name && clObj2->upvalues.size()==clObj->upvalues.size() && asUpvalue(clObj2->upvalues[0])->closed.equals(Value::intVal(3), true);
            results.push_back({"closure_round", pass, pass?"ok":"mismatch"});
        } catch(std::exception& e) {
            results.push_back({"closure_round", false, std::string("exception: ")+e.what()});
        }
    }

    return results;
}



bool Value::resolveFuture()
{
    if (!isFuture(*this))
        return true;

    ObjFuture* fut = asFuture(*this);
    auto& vm { VM::instance() };
    auto thread = VM::thread;
    auto& gc = SimpleMarkSweepGC::instance();

    bool added = false;
    while (fut->future.wait_for(std::chrono::microseconds(0)) != std::future_status::ready) {
        if (!added) {
            fut->addWaiter(thread);
            added = true;
        }

        {
            // Readiness re-checked under the mutex Thread::wake() notifies
            // under: whatever resolves the future after this wakes the wait
            // at once.  The 1ms is the fallback.
            std::unique_lock<std::mutex> lk(thread->sleepMutex);
            thread->threadSleep = true;
            if (fut->future.wait_for(std::chrono::microseconds(0)) != std::future_status::ready)
                thread->sleepCondVar.wait_for(lk, std::chrono::milliseconds(1));
            thread->threadSleep = false;
        }

        vm.processPendingEvents();
        // A bridged host (the wasm build) fulfills some futures from replies
        // that only arrive via the host event loop's inbound drain -- which
        // runs on THIS thread. Sleeping without pumping would deadlock those.
        if (const auto& hostLoop = vm.hostEventLoop(); hostLoop && VM::onMainThread())
            hostLoop->pump();
        if (thread) {
            gc.safepoint(*thread);
        }
    }

    if (fut->future.wait_for(std::chrono::microseconds(0)) == std::future_status::ready) {
        Value resolved = fut->asValue();
        *this = resolved;
        if (isException(resolved)) {
            vm.raiseException(resolved);
            return false;
        }
    }

    return true;
}

FutureStatus Value::tryResolveFuture()
{
    if (!isFuture(*this))
        return FutureStatus::Resolved;

    ObjFuture* fut = asFuture(*this);
    if (fut->future.wait_for(std::chrono::microseconds(0)) != std::future_status::ready) {
        // Not ready — register this thread as a waiter so wakeWaiters() wakes us
        fut->addWaiter(VM::thread);
        return FutureStatus::Pending;
    }

    // Ready — resolve in-place
    Value resolved = fut->asValue();
    *this = resolved;
    if (isException(resolved)) {
        VM::instance().raiseException(resolved);
        return FutureStatus::Error;
    }
    return FutureStatus::Resolved;
}

void Value::resolveSignal()
{
    if (isSignal(*this))
        *this = asSignal(*this)->signal->lastValue();
}

void Value::resolve()
{
    if (!resolveFuture())
        return;
    resolveSignal();
}



Value roxal::defaultValue(ValueType t)
{
    switch (t) {
        case ValueType::Nil: return Value::nilVal();
        case ValueType::Bool: return Value::falseVal();
        case ValueType::Byte: return Value::byteVal(0);
        case ValueType::Int: return Value::intVal(0);
        case ValueType::Real: return Value::realVal(0.0);
        case ValueType::Decimal: throw std::runtime_error("decimal unimplemented");
        case ValueType::Enum: throw std::runtime_error("Can't create default enum value without type"); // shouldn't be called for this t
        case ValueType::Type: return Value::typeVal(ValueType::Nil);
        case ValueType::String: return Value::stringVal(ustring());
        case ValueType::Range: return Value::rangeVal();
        case ValueType::List: return Value::listVal();
        case ValueType::Dict: return Value::dictVal();
        case ValueType::Vector: return Value::vectorVal();
        case ValueType::Matrix: return Value::matrixVal();
        case ValueType::Signal: throw std::runtime_error("Can't default-construct signal");
        case ValueType::Event: return Value::eventVal();
        case ValueType::Orient: return Value::orientVal();
        case ValueType::Tensor:
        case ValueType::Object:
        case ValueType::Actor:
        default:
            throw std::runtime_error("default value unimplemented for type "+to_string(t));
    }
    return Value::nilVal();
}





Value roxal::toType(ValueType t, Value v, bool strict)
{
    // nil flows freely into reference-identity target types (list, dict,
    // object, actor, string, signal, event, function, closure, tensor,
    // module). Rejected for value-shaped types (vector, matrix, range,
    // orient, enum, primitives), which must default to a constructed value.
    if (v.isNil() && t != ValueType::Nil) {
        if (isNilAcceptableTargetType(t))
            return v;
        throw std::invalid_argument("unable to convert nil to " + to_string(t));
    }

    if (!v.isBoxed()) {
        if (v.type() == t)
            return v;
    }
    else {
        auto pobj = asObjPrimitive(v);
        if (pobj->valueType() == t) {
            if (t == ValueType::Int && fitsInInt32(pobj->as.integer))
                return Value::intVal(pobj->as.integer);
            return v;
        }
        Value unboxedv { v };
        unboxedv.unbox();
        if (!unboxedv.isBoxed())
            return toType(t, unboxedv, strict);
    }

    switch (t) {
        case ValueType::Bool: return Value::boolVal(v.asBool(strict));
        case ValueType::Byte: return Value::byteVal(v.asByte(strict));
        case ValueType::Real: return Value::realVal(v.asReal(strict));
        case ValueType::Int: return Value::intVal(v.asInt(strict));
        case ValueType::String: {
            // allow conversion of typed exceptions to just the message text
            if (isException(v)) {
                ObjException* ex = asException(v);
                Value msg = ex->message;
                if (isString(msg))
                    return msg;
                if (!msg.isNil())
                    return Value::stringVal(toUnicodeString(toString(msg)));
                return Value::stringVal(ustring());
            }

            // TODO: use alternate 'non-debug' string conversion only utilizing ustring
            return Value::stringVal(toUnicodeString(toString(v)));
        } break;
        case ValueType::Range: {
            if (v.type() == ValueType::Range)
                return v;
            if (!strict)
                return Value::rangeVal(v,v,Value::intVal(1),true);
        } break;
        case ValueType::List: {
            if ((v.type() == ValueType::Range) && !strict)
                return Value::listVal(v);
        } break;
        case ValueType::Dict: {
            // can convert objects to dict of property, value pairs (non-strict only)

            // NOTE: This conversion accesses backing field values directly, NOT getters.
            //  For properties with getters (especially computed properties), the backing
            //  field value may be stale or default. To get computed values, call getters
            //  before conversion or manually construct the dict.
            //
            // FIXME: current object instances don't store property names for properties
            //  added by assignment at runtime (the properties map keys are property name string hashes only)
            //  Hence, currently, only the properties declared in the type object declaration are
            //  included in the dict!

            if (isObjectInstance(v) && !strict) {
                Value dictValue { Value::dictVal({}) };

                ObjectInstance* vObj = asObjectInstance(v);
                ObjObjectType* vObjType = asObjectType(vObj->instanceType);
                for (const auto& entry : vObjType->orderedPublicProperties()) {
                    auto propName { Value::stringVal(entry.property->name) };
                    #ifdef DEBUG_BUILD
                    assert(vObj->findProperty(entry.key) != nullptr);
                    #endif
                    asDict(dictValue)->store(propName,
                                             vObj->propertySlot(entry.key).value);
                }
                return dictValue;
            }
        } break;
        //TODO: add more conversions
    }
    throw std::invalid_argument("unable to convert value of type "+to_string(v.type())+" to "+to_string(t));
}


Value roxal::toType(const Value& typeSpec, Value v, bool strict)
{
    if (isTypeSpec(typeSpec)) {
        ObjTypeSpec* ts = asTypeSpec(typeSpec);

        if (ts->typeValue == ValueType::Nil)
            return v;

        if (v.isNil()) {
            if (isNilAcceptableTargetType(ts->typeValue))
                return v;
            throw std::invalid_argument("unable to convert nil to " + to_string(ts->typeValue));
        }

        if (ts->typeValue == ValueType::Enum) {
            ObjObjectType* enumType = dynamic_cast<ObjObjectType*>(ts);
            if (enumType == nullptr || !enumType->isEnumeration)
                throw std::invalid_argument("toType: typeSpec is not an enumeration type");

            std::function<Value(Value)> convertEnum = [&](Value source) -> Value {
                if (isFuture(source)) {
                    Value resolved { source };
                    if (!resolved.resolveFuture())
                        return resolved;
                    return convertEnum(resolved);
                }

                if (isSignal(source)) {
                    Value sample = asSignal(source)->signal->lastValue();
                    return convertEnum(sample);
                }

                if (source.isEnum()) {
                    if (source.enumTypeId() == enumType->enumTypeId)
                        return source;
                    throw std::invalid_argument("unable to convert value of type enum to enum");
                }

                if (isString(source)) {
                    if (strict)
                        throw std::invalid_argument("unable to convert value of type string to enum in strict mode");

                    ObjString* str = asStringObj(source);
                    auto it = enumType->enumLabelValues.find(str->hash);
                    if (it != enumType->enumLabelValues.end() && it->second.first == str->s)
                        return it->second.second;

                    for (const auto& entry : enumType->enumLabelValues) {
                        if (entry.second.first == str->s)
                            return entry.second.second;
                    }

                    throw std::invalid_argument(
                        "enum type '" + toUTF8StdString(enumType->name) +
                        "' has no label '" + toUTF8StdString(str->s) + "'");
                }

                if (source.isNil())
                    throw std::invalid_argument("unable to convert value of type nil to enum");

                throw std::invalid_argument(
                    "Type enum '" + toUTF8StdString(enumType->name) +
                    "' conversion requires a string label (not " + source.typeName() + ").");
            };

            return convertEnum(v);
        }

        if (ts->typeValue == ValueType::Object || ts->typeValue == ValueType::Actor) {
            if (v.is(typeSpec))
                return v;
            throw std::invalid_argument("unable to convert value of type "+to_string(v.type())+" to "+to_string(ts->typeValue));
        }

        return toType(ts->typeValue, v, strict);
    }

    if (typeSpec.isType())
        return toType(typeSpec.asType(), v, strict);

    throw std::invalid_argument("toType: typeSpec argument is not a type specification");
}


Value roxal::construct(ValueType type, std::vector<Value>::const_iterator begin, std::vector<Value>::const_iterator end)
{
    // If a single signal of the target built-in type is passed, sample it and use its value.
    if ((end - begin) == 1 && type != ValueType::Signal) {
        const Value& arg0 = *begin;
        if (isSignal(arg0)) {
            Value sample = asSignal(arg0)->signal->lastValue();
            if (sample.type() == type) {
                // If the sampled value has value semantics and is an object, make a fresh copy via its constructor;
                // otherwise return the sampled value directly.
                if (sample.isObj() && sample.valueSemantics()) {
                    std::vector<Value> sampleArg{sample};
                    return construct(type, sampleArg.begin(), sampleArg.end());
                }
                return sample;
            }
        }
    }

    if (type == ValueType::Event) {
        if (begin != end)
            throw std::runtime_error("event constructor expects no arguments");
        return Value::eventInstanceVal(Value::eventVal());
    }

    if (begin == end) {
        if (type == ValueType::Signal)
            throw std::runtime_error("signal constructor expects frequency and optional initial value");
        return defaultValue(type);
    }

    if (type == ValueType::Signal) {
        size_t count = end - begin;
        if (count < 1 || count > 4 || !(*begin).isNumber())
            throw std::runtime_error("signal constructor expects frequency, optional initial value, optional name and optional domain (\"rt\" or \"background\")");

        double freq = toType(ValueType::Real, *begin, false).asReal();
        Value initial = Value::nilVal();
        if (count >= 2)
            initial = *(begin + 1);

        std::string nameStr;
        if (count >= 3)
            nameStr = toString(*(begin + 2));

        df::Signal::Domain domain = df::Signal::Domain::RT;
        if (count >= 4) {
            std::string domainStr = toString(*(begin + 3));
            if (domainStr == "background")
                domain = df::Signal::Domain::Background;
            else if (domainStr != "rt")
                throw std::runtime_error("signal constructor domain must be \"rt\" or \"background\", got '"+domainStr+"'");
        }

        std::string autoName = df::DataflowEngine::uniqueFuncName("signal("+ std::to_string(int(freq)) + "," + toString(initial) + ")");
        std::string finalName = nameStr.empty() ? autoName : nameStr;

        auto sig = df::Signal::newSourceSignal(freq, initial, finalName, domain);
        return Value::signalVal(sig);
    }

    if (type == ValueType::Byte) {
        size_t count = end - begin;
        if (count == 1) {
            Value arg = *begin;
            if (isList(arg)) {
                auto bits = asList(arg)->getElements();
                if (bits.size() != 8)
                    throw std::runtime_error("byte constructor expects list of 8 bools or 0/1 ints");
                uint8_t value = 0;
                for (size_t i = 0; i < bits.size(); ++i) {
                    Value b = bits[i];
                    bool bit;
                    if (b.isBool())
                        bit = b.asBool();
                    else if (b.isInt() || b.isByte()) {
                        int iv = b.asInt(false);
                        if (iv != 0 && iv != 1)
                            throw std::runtime_error("byte bit list elements must be 0 or 1");
                        bit = iv != 0;
                    } else {
                        throw std::runtime_error("byte constructor expects list of bools or ints");
                    }
                    if (bit)
                        value |= uint8_t(1u << (7 - i));
                }
                return Value::byteVal(value);
            }
        }
    }

    // Note: the bit-list (32 bools) and byte-list (4 bytes) overloads of
    // int(...) were removed in favor of the more general and unambiguous
    // sys.from_bytes(bytes, dtype='int', signed=false [, endian]) and
    // sys.bits_to_bytes(bits) builtins, which support all widths (1/2/4/8
    // bytes), explicit endian control, and strict element validation.
    // byte([8 bits]) is kept since it composes correctly with bits_to_bytes
    // (MSB-first within byte) and is a useful single-byte shorthand.

    if (type == ValueType::Vector) {
        size_t count = end - begin;
        if (count == 0) {
            return Value::vectorVal();
        } else if (count == 1) {
            Value arg = *begin;
            if (arg.isInt())
                return Value::vectorVal(arg.asInt());
            if (isList(arg)) {
                auto listVals = asList(arg)->getElements();
                Eigen::VectorXd vals(listVals.size());

                // Check if any element is a quantity
                bool hasQuantity = false;
                for (size_t i = 0; i < listVals.size(); ++i) {
                    if (isObjectInstance(listVals[i])) { hasQuantity = true; break; }
                }

                if (hasQuantity) {
                    std::array<int32_t,4> dims = {0,0,0,0};
                    bool isDimensioned = false;
                    for (size_t i = 0; i < listVals.size(); ++i) {
                        double siVal;
                        if (!tryExtractQuantity(listVals[i], siVal, dims, isDimensioned, /*requireMatchingDims=*/false))
                            throw std::runtime_error("vector from list with quantities: all elements must be quantities or zero");
                        vals[i] = siVal;
                    }
                } else {
                    for (size_t i = 0; i < listVals.size(); ++i) {
                        if (!listVals[i].isNumber() && !isSignal(listVals[i]))
                            throw std::runtime_error("vector constructor expects list of numeric elements");
                        vals[i] = toType(ValueType::Real, listVals[i], false).asReal();
                    }
                }

                return Value::vectorVal(vals);
            }
            if (isVector(arg)) {
                return Value(asVector(arg)->clone(nullptr));
            }
            if (isMatrix(arg)) {
                // Only allow 1×n or n×1 matrices
                auto mat = asMatrix(arg);
                int rows = mat->mat().rows();
                int cols = mat->mat().cols();
                if (rows == 1) {
                    // Row vector
                    Eigen::VectorXd vals(cols);
                    for (int c = 0; c < cols; ++c)
                        vals[c] = mat->mat()(0, c);
                    return Value::vectorVal(vals);
                } else if (cols == 1) {
                    // Column vector
                    Eigen::VectorXd vals(rows);
                    for (int r = 0; r < rows; ++r)
                        vals[r] = mat->mat()(r, 0);
                    return Value::vectorVal(vals);
                } else {
                    throw std::runtime_error("vector(matrix) requires a 1×n or n×1 matrix, got " +
                        std::to_string(rows) + "×" + std::to_string(cols));
                }
            }
            if (isTensor(arg)) {
                // Only allow 1D tensors
                auto t = asTensor(arg);
                if (t->rank() != 1)
                    throw std::runtime_error("vector(tensor) requires a 1D tensor, got rank " +
                        std::to_string(t->rank()));
                Eigen::VectorXd vals(t->numel());
                for (int64_t i = 0; i < t->numel(); ++i)
                    vals[i] = t->at(i);
                return Value::vectorVal(vals);
            }
            throw std::runtime_error("vector constructor expects int length, list of reals, vector, 1-row/col matrix, or 1D tensor");
        } else {
            throw std::runtime_error("vector constructor with >1 arg unimplemented");
        }
    }

    if (type == ValueType::Matrix) {
        size_t count = end - begin;
        if (count == 0) {
            return Value::matrixVal();
        }
        if (count == 2 && begin->isInt() && (begin + 1)->isInt()) {
            // matrix(rows, cols) - create zero matrix of given size
            int32_t rows = begin->asInt();
            int32_t cols = (begin + 1)->asInt();
            return Value::matrixVal(rows, cols);
        }
        if (count == 1) {
            Value arg = *begin;
            if (isList(arg)) {
                auto rowsVals = asList(arg)->getElements();
                if (rowsVals.size() == 0)
                    return Value::matrixVal();

                if (!isList(rowsVals[0]) && !isVector(rowsVals[0])) {
                    int colCount = rowsVals.size();
                    Eigen::MatrixXd vals(1, colCount);
                    for(int c=0; c<colCount; ++c)
                        vals(0,c) = toType(ValueType::Real, rowsVals[c], false).asReal();
                    return Value::matrixVal(vals);
                }

                size_t rowCount = rowsVals.size();
                int colCount = -1;
                // determine column count from first row
                if (isList(rowsVals[0]))
                    colCount = asList(rowsVals[0])->length();
                else if (isVector(rowsVals[0]))
                    colCount = asVector(rowsVals[0])->length();
                else
                    throw std::runtime_error("matrix constructor expects list of lists or vectors");
                Eigen::MatrixXd vals(rowCount, colCount);
                for(size_t r=0; r<rowCount; ++r) {
                    auto rowVal = rowsVals[r];
                    if (isList(rowVal)) {
                        auto rowList = asList(rowVal)->getElements();
                        if ((int)rowList.size() != colCount)
                            throw std::runtime_error("matrix rows must have equal length");
                        for(int c=0; c<colCount; ++c)
                            vals(r,c) = toType(ValueType::Real, rowList[c], false).asReal();
                    } else if (isVector(rowVal)) {
                        auto vec = asVector(rowVal);
                        if (vec->length() != colCount)
                            throw std::runtime_error("matrix rows must have equal length");
                        for(int c=0; c<colCount; ++c)
                            vals(r,c) = vec->vec()[c];
                    } else {
                        throw std::runtime_error("matrix constructor expects list of lists or vectors");
                    }
                }
                return Value::matrixVal(vals);
            }
            if (isVector(arg)) {
                auto vec = asVector(arg);
                Eigen::MatrixXd vals(1, vec->length());
                for(int c=0; c<vec->length(); ++c)
                    vals(0,c) = vec->vec()[c];
                return Value::matrixVal(vals);
            }
            if (isMatrix(arg)) {
                return Value(asMatrix(arg)->clone(nullptr));
            }
            if (isTensor(arg)) {
                // Only allow 1D or 2D tensors
                auto t = asTensor(arg);
                if (t->rank() == 1) {
                    // 1D tensor → 1-row matrix
                    Eigen::MatrixXd vals(1, t->numel());
                    for (int64_t c = 0; c < t->numel(); ++c)
                        vals(0, c) = t->at(c);
                    return Value::matrixVal(vals);
                } else if (t->rank() == 2) {
                    // 2D tensor → matrix
                    int64_t rows = t->shape()[0];
                    int64_t cols = t->shape()[1];
                    Eigen::MatrixXd vals(rows, cols);
                    for (int64_t r = 0; r < rows; ++r)
                        for (int64_t c = 0; c < cols; ++c)
                            vals(r, c) = t->at(r * cols + c);
                    return Value::matrixVal(vals);
                } else {
                    throw std::runtime_error("matrix(tensor) requires a 1D or 2D tensor, got rank " +
                        std::to_string(t->rank()));
                }
            }
            throw std::runtime_error("matrix constructor expects list, vector, matrix, or 1D/2D tensor");
        } else {
            throw std::runtime_error("matrix constructor with incorrect arg count");
        }
    }

    if (type == ValueType::Tensor) {
        size_t count = end - begin;
        if (count == 0) {
            return Value::tensorVal();
        }
        if (count >= 1) {
            std::vector<int64_t> shape;
            TensorDType dtype = TensorDType::Float64;
            std::vector<double> data;
            bool hasData = false;
            auto it = begin;

            // Check if first arg is a list (old syntax) or int (new varargs syntax)
            if (isList(*it)) {
                // tensor([shape], ...) - list-based shape
                auto shapeList = asList(*it)->getElements();
                shape.reserve(shapeList.size());
                for (const auto& v : shapeList) {
                    if (!v.isInt())
                        throw std::runtime_error("tensor shape elements must be integers");
                    shape.push_back(v.asInt());
                }
                ++it;
            } else if (it->isInt()) {
                // tensor(dim1, dim2, ...) - varargs shape
                while (it != end && it->isInt()) {
                    shape.push_back(it->asInt());
                    ++it;
                }
            } else if (isTensor(*it)) {
                // tensor(existingTensor) - copy
                return Value(asTensor(*it)->clone(nullptr));
            } else if (isVector(*it)) {
                // tensor(vector) → 1D tensor
                auto vec = asVector(*it);
                std::vector<int64_t> vecShape = { static_cast<int64_t>(vec->length()) };
                std::vector<double> vecData(vec->vec().data(), vec->vec().data() + vec->length());
                return Value::tensorVal(vecShape, vecData, TensorDType::Float64);
            } else if (isMatrix(*it)) {
                // tensor(matrix) → 2D tensor
                auto mat = asMatrix(*it);
                int64_t rows = mat->mat().rows();
                int64_t cols = mat->mat().cols();
                std::vector<int64_t> matShape = { rows, cols };
                std::vector<double> matData;
                matData.reserve(rows * cols);
                for (int64_t r = 0; r < rows; ++r)
                    for (int64_t c = 0; c < cols; ++c)
                        matData.push_back(mat->mat()(r, c));
                return Value::tensorVal(matShape, matData, TensorDType::Float64);
            } else {
                throw std::runtime_error("tensor constructor expects shape list, dimension ints, tensor, vector, or matrix");
            }

            // Process remaining arguments (data list and/or dtype string)
            // When named params are used, missing optional args come as nil
            for (; it != end; ++it) {
                Value arg = *it;
                if (arg.isNil()) {
                    // Skip nil (default value for missing named param)
                    continue;
                } else if (isList(arg)) {
                    // Data list
                    auto dataList = asList(arg)->getElements();
                    data.reserve(dataList.size());
                    for (const auto& v : dataList) {
                        if (!v.isNumber())
                            throw std::runtime_error("tensor data elements must be numeric");
                        data.push_back(v.isInt() ? static_cast<double>(v.asInt()) : v.asReal());
                    }
                    hasData = true;
                } else if (isString(arg)) {
                    // dtype string
                    dtype = tensorDTypeFromString(toUTF8StdString(asStringObj(arg)->s));
                } else {
                    throw std::runtime_error("tensor constructor: unexpected argument after shape");
                }
            }

            if (hasData) {
                return Value::tensorVal(shape, data, dtype);
            } else {
                return Value::tensorVal(shape, dtype);
            }
        }
        throw std::runtime_error("tensor constructor: invalid arguments");
    }

    if (end - 1 == begin)
        // pass non-stict as this is an explicit construction/conversion
        return toType(type, *begin, /*strict=*/false);
    throw std::runtime_error("type constructors with >1 arg unimplemented");
    return Value::nilVal();
}




ValueType roxal::binaryOpType(Value l, Value r)
{
    // Determine result builtin type of numeric/bool binary operations
    // according to conversions.md.

    auto lt = l.type();
    auto rt = r.type();

    // bool op bool -> bool
    if (lt == ValueType::Bool && rt == ValueType::Bool)
        return ValueType::Bool;

    // Decimal has highest precedence after bool/bool
    if (lt == ValueType::Decimal || rt == ValueType::Decimal)
        return ValueType::Decimal;

    // Next is real if either operand is real
    if (lt == ValueType::Real || rt == ValueType::Real)
        return ValueType::Real;

    // All remaining numeric combinations yield int
    return ValueType::Int;
}


bool roxal::isFalsey(const Value& v)
{
    return v.isNil() || (v.isBool() && !v.asBool());
}

bool roxal::isTruthy(const Value& v)
{
    return (v.isBool() && v.asBool());
}




namespace {

// Elementwise tensor kernels: dispatch the dtype ONCE (withTensorDType) and run
// a tight typed loop — one COW/write-epoch via rawDataMut() instead of per
// element via setAt(). Math stays double-mediated (T → double → op → cast back),
// bit-identical to the at()/setAt() element semantics; the double-mediated
// generic path (still one rawDataMut(), never a setAt() loop) is the fallback
// for Float16/Bool and mixed-dtype operands.
// Callers must do all validation (shape, zero divisors) BEFORE calling — the
// result is allocated here and a throw across a live newObj ptr terminates.

template <typename OP>
Value tensorEwTensorTensor(const ObjTensor* lt, const ObjTensor* rt, OP op)
{
    auto result = newTensorObj(lt->shape(), lt->dtype());
    ObjTensor* out = result.get();
    const int64_t n = lt->numel();
    const bool fast = lt->dtype() == rt->dtype() &&
        withTensorDType(lt->dtype(), [&]<typename T>() {
            const T* a = static_cast<const T*>(lt->rawData());
            const T* b = static_cast<const T*>(rt->rawData());
            T* o = static_cast<T*>(out->rawDataMut());
            for (int64_t i = 0; i < n; ++i)
                o[i] = static_cast<T>(op(static_cast<double>(a[i]), static_cast<double>(b[i])));
        });
    if (!fast) {
        const void* a = lt->rawData();
        const void* b = rt->rawData();
        void* o = out->rawDataMut();
        for (int64_t i = 0; i < n; ++i)
            tensorRawSetElementFromDouble(o, out->dtype(), i,
                op(tensorRawElementAsDouble(a, lt->dtype(), i),
                   tensorRawElementAsDouble(b, rt->dtype(), i)));
    }
    return Value::objVal(std::move(result));
}

// Unary map over one tensor (the scalar of a tensor⊕scalar op is baked into
// `op`, preserving operand order for the non-commutative cases).
template <typename OP>
Value tensorEwMap(const ObjTensor* t, OP op)
{
    auto result = newTensorObj(t->shape(), t->dtype());
    ObjTensor* out = result.get();
    const int64_t n = t->numel();
    const bool fast = withTensorDType(t->dtype(), [&]<typename T>() {
        const T* a = static_cast<const T*>(t->rawData());
        T* o = static_cast<T*>(out->rawDataMut());
        for (int64_t i = 0; i < n; ++i)
            o[i] = static_cast<T>(op(static_cast<double>(a[i])));
    });
    if (!fast) {
        const void* a = t->rawData();
        void* o = out->rawDataMut();
        for (int64_t i = 0; i < n; ++i)
            tensorRawSetElementFromDouble(o, out->dtype(), i,
                op(tensorRawElementAsDouble(a, t->dtype(), i)));
    }
    return Value::objVal(std::move(result));
}

double scalarOf(const Value& v)
{
    return v.isInt() ? static_cast<double>(v.asInt()) : v.asReal();
}

} // namespace

Value roxal::negate(Value v)
{
    if (v.isInt() || v.isByte()) {
        int64_t res;
        int64_t val = v.asInt();
        if (__builtin_sub_overflow(int64_t(0), val, &res))
            throw std::overflow_error("integer negation overflow");
        return Value::intVal(res);
    }
    else if (v.isReal())
        return Value::realVal(-v.asReal());
    else if (isVector(v)) {
        const ObjVector* vec = asVector(v);
        Eigen::VectorXd result = -vec->vec();
        return Value::vectorVal(result);
    }
    else if (isMatrix(v)) {
        const ObjMatrix* mat = asMatrix(v);
        Eigen::MatrixXd result = -mat->mat();
        return Value::matrixVal(result);
    }
    else if (isTensor(v)) {
        return tensorEwMap(asTensor(v), [](double a) { return -a; });
    }
    else if (v.isBool())
        return Value::boolVal(!v.asBool());
    else if (v.isNil())
        throw std::invalid_argument("unable to convert nil to bool");

    // TODO: decimal

    if (isSignal(v)) {
        return signalUnaryOp("negate",
                             [](Value a) { return negate(a); },
                             v);
    }

    throw std::invalid_argument("Operand must be a number, bool or nil");
}

static Value roxal::signalUnaryOp(const std::string& name,
                                  const std::function<Value(Value)>& op,
                                  Value v)
{
    df::FuncNode::ConstArgMap constArgs;
    std::vector<ptr<df::Signal>> sigArgs;
    std::vector<std::string> paramNames{"val"};

    if (isSignal(v))
        sigArgs.push_back(asSignal(v)->signal);
    else
        constArgs["val"] = createFrozenSnapshot(v); // never share a mutable ref with the DF thread

    auto uniqueName = df::DataflowEngine::uniqueFuncName(name);
    ptr<df::FuncNode> node = roxal::make_ptr<df::FuncNode>(
        uniqueName,
        [op](const df::Values& vals) -> df::Values {
            return df::Values{ op(vals[0]) };
        },
        paramNames,
        constArgs,
        sigArgs);

    node->addToEngine();
    auto outputs = node->outputs();
    df::DataflowEngine::instance()->initializeNode(node);
    return Value::signalVal(outputs[0]);
}

static Value signalBinaryOp(const std::string& name,
                            const std::function<Value(Value, Value)>& op,
                            Value l, Value r)
{
    df::FuncNode::ConstArgMap constArgs;
    std::vector<ptr<df::Signal>> sigArgs;
    std::vector<std::string> paramNames{"lhs", "rhs"};

    if (isSignal(l))
        sigArgs.push_back(asSignal(l)->signal);
    else
        constArgs["lhs"] = createFrozenSnapshot(l); // never share a mutable ref with the DF thread

    if (isSignal(r))
        sigArgs.push_back(asSignal(r)->signal);
    else
        constArgs["rhs"] = createFrozenSnapshot(r);

    auto uniqueName = df::DataflowEngine::uniqueFuncName(name);
    ptr<df::FuncNode> node = roxal::make_ptr<df::FuncNode>(
        uniqueName,
        [op](const df::Values& vals) -> df::Values {
            return df::Values{ op(vals[0], vals[1]) };
        },
        paramNames,
        constArgs,
        sigArgs);

    node->addToEngine();
    auto outputs = node->outputs();
    df::DataflowEngine::instance()->initializeNode(node);
    return Value::signalVal(outputs[0]);
}

Value roxal::add(Value l, Value r)
{
    if (l.isNumber() && r.isNumber()) {
        ValueType resultType(binaryOpType(l,r));
        switch (resultType) {
            case ValueType::Int: {
                int64_t res;
                if (__builtin_add_overflow(l.asInt(), r.asInt(), &res))
                    throw std::overflow_error("integer addition overflow");
                return Value::intVal(res);
            }
            case ValueType::Real: return Value::realVal(l.asReal()+r.asReal());
            case ValueType::Byte: return Value::byteVal(l.asByte()+r.asByte());
            //... decimal
            default: ;
        }
    }
    else if (isVector(l) && isVector(r)) {
        const ObjVector* lv = asVector(l);
        const ObjVector* rv = asVector(r);
        if (lv->length() != rv->length())
            throw std::invalid_argument("Vector addition requires vectors of same length");
        Eigen::VectorXd result = lv->vec() + rv->vec();
        return Value::vectorVal(result);
    }
    else if (isMatrix(l) && isMatrix(r)) {
        const ObjMatrix* lm = asMatrix(l);
        const ObjMatrix* rm = asMatrix(r);
        if (lm->rows() != rm->rows() || lm->cols() != rm->cols())
            throw std::invalid_argument("Matrix addition requires matrices of same size");
        Eigen::MatrixXd result = lm->mat() + rm->mat();
        return Value::matrixVal(result);
    }
    else if (isTensor(l) && isTensor(r)) {
        const ObjTensor* lt = asTensor(l);
        const ObjTensor* rt = asTensor(r);
        if (lt->shape() != rt->shape())
            throw std::invalid_argument("Tensor addition requires tensors of same shape");
        return tensorEwTensorTensor(lt, rt, [](double a, double b) { return a + b; });
    }
    else if (isTensor(l) && r.isNumber()) {
        const double s = scalarOf(r);
        return tensorEwMap(asTensor(l), [s](double a) { return a + s; });
    }
    else if (l.isNumber() && isTensor(r)) {
        const double s = scalarOf(l);
        return tensorEwMap(asTensor(r), [s](double a) { return s + a; });
    }
    else if (isSignal(l) || isSignal(r)) {
        return signalBinaryOp("add",
                              [](Value a, Value b) { return add(a, b); },
                              l, r);
    }
    else if (isString(l)) {
        // String concatenation — string behaves as if it has a built-in
        // operator+ (mirrors the VM Add handler, so lifted dataflow nodes
        // can stringify per tick).  A non-string LHS with string RHS stays
        // an error, matching scalar semantics.
        return Value::stringVal(asUString(l) + toUnicodeString(toString(r)));
    }
    else if (isList(l) && isList(r)) {
        // List + List → concatenation. New top-level list; element refs are
        // shared (shallow) from BOTH operands (Python-style). LHS is never mutated.
        ObjList* lv = asList(l);
        const ObjList* rv = asList(r);

        auto result = lv->shallowClone();  // share LHS element refs (COW)
        static_cast<ObjList*>(result.get())->concatenate(rv);  // ensureUnique COW-copies the vector, then shares RHS refs

        return Value::objVal(std::move(result));
    }
    else if (isList(l)) {
        // List + non-list is not allowed: `+` is list-only concatenation, matching
        // vector/dict operand rules. To add a single element use list.append(x); to
        // concatenate a one-element list use list + [x].
        throw std::invalid_argument("Cannot add " + r.typeName() + " to a list "
                                    "(use list.append(x) to add a single element, or list + [x] to concatenate)");
    }
    throw std::invalid_argument("unsupported operand types to add() - "+l.typeName()+" and "+r.typeName());
}


Value roxal::subtract(Value l, Value r)
{
    if (isVector(l) && isVector(r)) {
        const ObjVector* lv = asVector(l);
        const ObjVector* rv = asVector(r);
        if (lv->length() != rv->length())
            throw std::invalid_argument("Vector subtraction requires vectors of same length");
        Eigen::VectorXd result = lv->vec() - rv->vec();
        return Value::vectorVal(result);
    }
    else if (isMatrix(l) && isMatrix(r)) {
        const ObjMatrix* lm = asMatrix(l);
        const ObjMatrix* rm = asMatrix(r);
        if (lm->rows() != rm->rows() || lm->cols() != rm->cols())
            throw std::invalid_argument("Matrix subtraction requires matrices of same size");
        Eigen::MatrixXd result = lm->mat() - rm->mat();
        return Value::matrixVal(result);
    }
    else if (isTensor(l) && isTensor(r)) {
        const ObjTensor* lt = asTensor(l);
        const ObjTensor* rt = asTensor(r);
        if (lt->shape() != rt->shape())
            throw std::invalid_argument("Tensor subtraction requires tensors of same shape");
        return tensorEwTensorTensor(lt, rt, [](double a, double b) { return a - b; });
    }
    else if (isTensor(l) && r.isNumber()) {
        const double s = scalarOf(r);
        return tensorEwMap(asTensor(l), [s](double a) { return a - s; });
    }
    else if (l.isNumber() && isTensor(r)) {
        const double s = scalarOf(l);
        return tensorEwMap(asTensor(r), [s](double a) { return s - a; });
    }
    else if (isSignal(l) || isSignal(r)) {
        return signalBinaryOp("subtract",
                              [](Value a, Value b) { return subtract(a, b); },
                              l, r);
    }

    if (!l.isNumber())
        throw std::invalid_argument("LHS must be a number");
    if (!r.isNumber())
        throw std::invalid_argument("RHS must be a number");

    ValueType resultType(binaryOpType(l,r));
    switch (resultType) {
        case ValueType::Int: {
            int64_t res;
            if (__builtin_sub_overflow(l.asInt(), r.asInt(), &res))
                throw std::overflow_error("integer subtraction overflow");
            return Value::intVal(res);
        }
        case ValueType::Real: return Value::realVal(l.asReal()-r.asReal());
        case ValueType::Byte: return Value::byteVal(l.asByte()-r.asByte());
        //... decimal
        default: ;
    }
    return Value();
}


Value roxal::multiply(Value l, Value r)
{
    if (isVector(l) && isVector(r)) {
        const ObjVector* lv = asVector(l);
        const ObjVector* rv = asVector(r);
        if (lv->length() != rv->length())
            throw std::invalid_argument("Vector dot product requires vectors of same length");
        double dot = lv->vec().dot(rv->vec());
        return Value::realVal(dot);
    }
    if (isVector(l) && r.isNumber()) {
        const ObjVector* lv = asVector(l);
        double scalar = toType(ValueType::Real, r, false).asReal();
        Eigen::VectorXd result = lv->vec() * scalar;
        return Value::vectorVal(result);
    }
    if (l.isNumber() && isVector(r)) {
        const ObjVector* rv = asVector(r);
        double scalar = toType(ValueType::Real, l, false).asReal();
        Eigen::VectorXd result = rv->vec() * scalar;
        return Value::vectorVal(result);
    }
    if (isMatrix(l) && isMatrix(r)) {
        const ObjMatrix* lm = asMatrix(l);
        const ObjMatrix* rm = asMatrix(r);
        if (lm->cols() != rm->rows())
            throw std::invalid_argument("Matrix multiplication dimension mismatch");
        Eigen::MatrixXd result = lm->mat() * rm->mat();
        return Value::matrixVal(result);
    }
    if (isMatrix(l) && isVector(r)) {
        const ObjMatrix* lm = asMatrix(l);
        const ObjVector* rv = asVector(r);
        if (lm->cols() != rv->length())
            throw std::invalid_argument("Matrix and vector dimension mismatch");
        Eigen::VectorXd result = lm->mat() * rv->vec();
        return Value::vectorVal(result);
    }
    if (isVector(l) && isMatrix(r)) {
        const ObjVector* lv = asVector(l);
        const ObjMatrix* rm = asMatrix(r);
        if (lv->length() != rm->rows())
            throw std::invalid_argument("Vector and matrix dimension mismatch");
        Eigen::VectorXd result = lv->vec().transpose() * rm->mat();
        return Value::vectorVal(result);
    }
    if (isMatrix(l) && r.isNumber()) {
        const ObjMatrix* lm = asMatrix(l);
        double scalar = toType(ValueType::Real, r, false).asReal();
        Eigen::MatrixXd result = lm->mat() * scalar;
        return Value::matrixVal(result);
    }
    if (l.isNumber() && isMatrix(r)) {
        const ObjMatrix* rm = asMatrix(r);
        double scalar = toType(ValueType::Real, l, false).asReal();
        Eigen::MatrixXd result = scalar * rm->mat();
        return Value::matrixVal(result);
    }
    if (isTensor(l) && isTensor(r)) {
        // Element-wise multiplication
        const ObjTensor* lt = asTensor(l);
        const ObjTensor* rt = asTensor(r);
        if (lt->shape() != rt->shape())
            throw std::invalid_argument("Tensor element-wise multiplication requires tensors of same shape");
        return tensorEwTensorTensor(lt, rt, [](double a, double b) { return a * b; });
    }
    if (isTensor(l) && r.isNumber()) {
        const double s = scalarOf(r);
        return tensorEwMap(asTensor(l), [s](double a) { return a * s; });
    }
    if (l.isNumber() && isTensor(r)) {
        const double s = scalarOf(l);
        return tensorEwMap(asTensor(r), [s](double a) { return s * a; });
    }
    // Orient composition: orient * orient
    if (isOrient(l) && isOrient(r)) {
        Eigen::Quaterniond result = asOrient(l)->quat() * asOrient(r)->quat();
        return Value::orientVal(result.normalized());
    }
    // Orient * vector: rotate a 3D vector
    if (isOrient(l) && isVector(r)) {
        const ObjVector* rv = asVector(r);
        if (rv->length() != 3)
            throw std::invalid_argument("orient * vector requires a 3D vector");
        Eigen::Vector3d v(rv->vec()[0], rv->vec()[1], rv->vec()[2]);
        Eigen::Vector3d rotated = asOrient(l)->quat() * v;
        Eigen::VectorXd result(3);
        result[0] = rotated[0]; result[1] = rotated[1]; result[2] = rotated[2];
        return Value::vectorVal(result);
    }

    if (isSignal(l) || isSignal(r)) {
        return signalBinaryOp("multiply",
                              [](Value a, Value b) { return multiply(a, b); },
                              l, r);
    }

    if (!l.isNumber())
        throw std::invalid_argument("LHS must be a number");
    if (!r.isNumber())
        throw std::invalid_argument("RHS must be a number");

    ValueType resultType(binaryOpType(l,r));
    switch (resultType) {
        case ValueType::Int: {
            int64_t res;
            if (__builtin_mul_overflow(l.asInt(), r.asInt(), &res))
                throw std::overflow_error("integer multiplication overflow");
            return Value::intVal(res);
        }
        case ValueType::Real: return Value::realVal(l.asReal()*r.asReal());
        case ValueType::Byte: return Value::byteVal(l.asByte()*r.asByte());
        //... decimal
        default: ;
    }
    return Value();
}


Value roxal::divide(Value l, Value r)
{
    if (isTensor(l) && isTensor(r)) {
        // Element-wise division
        const ObjTensor* lt = asTensor(l);
        const ObjTensor* rt = asTensor(r);
        if (lt->shape() != rt->shape())
            throw std::invalid_argument("Tensor element-wise division requires tensors of same shape");
        // Scan divisors BEFORE allocating the result: a throw across a live
        // newObj unique_ptr terminates (UnreleasedObj contract).
        for (int64_t i = 0; i < rt->numel(); ++i)
            if (rt->at(i) == 0.0)
                throw ZeroDivisionError("Tensor division by zero");
        return tensorEwTensorTensor(lt, rt, [](double a, double b) { return a / b; });
    }
    if (isTensor(l) && r.isNumber()) {
        const double s = scalarOf(r);
        if (s == 0.0)
            throw ZeroDivisionError("Tensor division by zero");
        return tensorEwMap(asTensor(l), [s](double a) { return a / s; });
    }
    if (l.isNumber() && isTensor(r)) {
        const ObjTensor* rt = asTensor(r);
        for (int64_t i = 0; i < rt->numel(); ++i)
            if (rt->at(i) == 0.0)
                throw ZeroDivisionError("Tensor division by zero");
        const double s = scalarOf(l);
        return tensorEwMap(rt, [s](double a) { return s / a; });
    }
    if (isSignal(l) || isSignal(r)) {
        return signalBinaryOp("divide",
                              [](Value a, Value b) { return divide(a, b); },
                              l, r);
    }

    if (!l.isNumber())
        throw std::invalid_argument("LHS must be a number");
    if (!r.isNumber())
        throw std::invalid_argument("RHS must be a number");

    // Type-agnostic zero-divisor guard: covers every numeric result type
    // (Int/Real/Byte/Decimal), so the per-case arms below need no further check.
    if (toType(ValueType::Real, r, false).asReal() == 0.0)
        throw ZeroDivisionError("Divide by 0");

    ValueType resultType(binaryOpType(l,r));
    switch (resultType) {
        case ValueType::Int: {
            int64_t lhs = l.asInt();
            int64_t rhs = r.asInt();
            if (lhs == std::numeric_limits<int64_t>::min() && rhs == -1)
                throw std::overflow_error("integer division overflow");
            return Value::intVal(lhs / rhs);
        }
        case ValueType::Real: return Value::realVal(l.asReal()/r.asReal());
        case ValueType::Byte: return Value::byteVal(l.asByte()/r.asByte());
        //... decimal
        default: ;
    }
    return Value();
}


Value roxal::mod(Value l, Value r)
{
    // TODO: support Decimal

    if (isSignal(l) || isSignal(r)) {
        return signalBinaryOp("mod", [](Value a, Value b) { return mod(a, b); }, l, r);
    }

    // Elementwise on tensors (integer semantics, sign of dividend — like scalars).
    // Values are exact through the double-mediated at() path for all integer
    // dtypes (|v| < 2^53), so one generic loop covers every dtype.
    if (isTensor(l) && r.isNumber()) {
        int64_t rhs = toType(ValueType::Int, r, false).asInt();
        if (rhs == 0)
            throw ZeroDivisionError("Divide by 0");
        return tensorEwMap(asTensor(l), [rhs](double a) {
            return static_cast<double>(static_cast<int64_t>(a) % rhs);
        });
    }
    if (isTensor(l) && isTensor(r)) {
        const ObjTensor* lt = asTensor(l);
        const ObjTensor* rt = asTensor(r);
        if (lt->shape() != rt->shape())
            throw std::invalid_argument("Tensor rem requires tensors of same shape");
        // Check for zero divisors BEFORE allocating: a throw must not destroy
        // a live newObj unique_ptr (UnreleasedObj contract).
        const int64_t n = rt->numel();
        for (int64_t i = 0; i < n; ++i)
            if (static_cast<int64_t>(rt->at(i)) == 0)
                throw ZeroDivisionError("Divide by 0");
        return tensorEwTensorTensor(lt, rt, [](double a, double b) {
            return static_cast<double>(static_cast<int64_t>(a) % static_cast<int64_t>(b));
        });
    }

    if (!l.isNumber() && !l.isBool())
        throw std::invalid_argument("LHS must be an integer");
    if (!r.isNumber() && !r.isBool())
        throw std::invalid_argument("RHS must be an integer");

    int64_t lhs = toType(ValueType::Int, l, false).asInt();
    int64_t rhs = toType(ValueType::Int, r, false).asInt();
    if (rhs == 0)
        throw ZeroDivisionError("Divide by 0");
    return Value::intVal(lhs % rhs);
}

void roxal::copyInto(Value& lhs, const Value& rhs)
{
    // Copy-into updates its left side in place; it is never an assignment.
    // So a value that cannot change -- a primitive, or a string (immutable
    // and interned: equal strings share one object) -- cannot be copied into.
    if (!lhs.isObj() || isString(lhs))
        throw std::invalid_argument("cannot copy into an immutable " + to_string(lhs.type()));

    switch (objType(lhs)) {
        case ObjType::List:
            if (!isList(rhs))
                throw std::invalid_argument("copy into list requires list RHS");
            asList(lhs)->set(asList(rhs));
            break;
        case ObjType::Dict:
            if (!isDict(rhs))
                throw std::invalid_argument("copy into dict requires dict RHS");
            asDict(lhs)->set(asDict(rhs));
            break;
        case ObjType::Vector:
            if (!isVector(rhs))
                throw std::invalid_argument("copy into vector requires vector RHS");
            asVector(lhs)->set(asVector(rhs));
            break;
        case ObjType::Matrix:
            if (!isMatrix(rhs))
                throw std::invalid_argument("copy into matrix requires matrix RHS");
            asMatrix(lhs)->set(asMatrix(rhs));
            break;
        case ObjType::Orient:
            if (!isOrient(rhs))
                throw std::invalid_argument("copy into orient requires orient RHS");
            asOrient(lhs)->set(asOrient(rhs));
            break;
        case ObjType::Signal:
            if (!isSignal(rhs)) {
                // A value on the right sets the signal, exactly as .set() does.
                setSignalChecked(asSignal(lhs), rhs);
                break;
            }
            {
                // The engine makes the left df::Signal follow the right one;
                // both wrappers keep their signals (nothing is re-pointed).
                df::DataflowEngine::instance()->copyInto(asSignal(lhs)->signal,
                                                         asSignal(rhs)->signal);
            }
            break;
        case ObjType::Tensor:
            if (!isTensor(rhs))
                throw std::invalid_argument("copy into tensor requires tensor RHS");
            asTensor(lhs)->set(asTensor(rhs));
            break;
        case ObjType::Instance:
        case ObjType::Actor:
            throw std::runtime_error("copy into not supported for user-defined types");
        default:
            throw std::invalid_argument("cannot copy into an immutable " + to_string(lhs.type()));
    }
}


Value roxal::land(Value l, Value r)
{
    if (l.isBool() && r.isBool())
        return Value::boolVal(l.asBool() && r.asBool());

    if (!l.isBool() && !isSignal(l))
        throw std::invalid_argument("LHS must be a bool");
    if (!r.isBool() && !isSignal(r))
        throw std::invalid_argument("RHS must be a bool");

    if (isSignal(l) || isSignal(r)) {
        return signalBinaryOp("and",
                              [](Value a, Value b) { return land(a, b); },
                              l, r);
    }

    return Value::boolVal(l.asBool() && r.asBool());
}


Value roxal::lor(Value l, Value r)
{
    if (l.isBool() && r.isBool())
        return Value::boolVal(l.asBool() || r.asBool());

    if (!l.isBool() && !isSignal(l))
        throw std::invalid_argument("LHS must be a bool");
    if (!r.isBool() && !isSignal(r))
        throw std::invalid_argument("RHS must be a bool");

    if (isSignal(l) || isSignal(r)) {
        return signalBinaryOp("or",
                              [](Value a, Value b) { return lor(a, b); },
                              l, r);
    }

    return Value::boolVal(l.asBool() || r.asBool());
}


Value roxal::in(Value needle, Value container, bool strict)
{
    if (isSignal(needle) || isSignal(container)) {
        return signalBinaryOp("in",
                              [strict](Value n, Value c) { return in(n, c, strict); },
                              needle, container);
    }

    bool result = false;

    if (isList(container)) {
        ObjList* list = asList(container);
        for (int32_t i = 0; i < list->length(); i++) {
            if (needle.equals(list->getElement(i), strict)) {
                result = true;
                break;
            }
        }
    }
    else if (isDict(container)) {
        result = asDict(container)->contains(needle);
    }
    else if (isString(container)) {
        if (!isString(needle))
            throw std::invalid_argument("'in' for string requires string operand on left side");
        result = (asStringObj(container)->s.indexOf(asStringObj(needle)->s) >= 0);
    }
    else if (isRange(container)) {
        ObjRange* range = asRange(container);
        if (!needle.isNumber())
            throw std::invalid_argument("'in' for range requires numeric operand on left side");
        double val = needle.asReal();
        double start = range->start.isNil() ? 0 : range->start.asReal();
        double stop = range->stop.asReal();
        double step = range->step.isNil() ? 1.0 : range->step.asReal();

        if (step > 0) {
            bool inBounds = range->closed
                ? (val >= start && val <= stop)
                : (val >= start && val < stop);
            if (inBounds && step != 1.0) {
                double offset = val - start;
                result = (fmod(offset, step) == 0);
            } else {
                result = inBounds;
            }
        } else {
            // Negative step (reverse range)
            bool inBounds = range->closed
                ? (val <= start && val >= stop)
                : (val <= start && val > stop);
            if (inBounds && step != -1.0) {
                double offset = start - val;
                result = (fmod(offset, -step) == 0);
            } else {
                result = inBounds;
            }
        }
    }
    else
        throw std::invalid_argument("'in' operator requires list, dict, string, or range on right side");

    return Value::boolVal(result);
}


Value roxal::band(Value l, Value r)
{
    if (isSignal(l) || isSignal(r)) {
        return signalBinaryOp("band",
                              [](Value a, Value b) { return band(a, b); },
                              l, r);
    }

    if (isDict(l) && isDict(r)) {
        const ObjDict* ld = asDict(l);
        const ObjDict* rd = asDict(r);
        Value result { Value::dictVal() };

        auto lkeys = ld->keys();
        for (const auto& k : lkeys) {
            if (rd->contains(k)) {
                asDict(result)->store(k, ld->at(k));
            }
        }

        return result;
    }


    if ((l.isBool() || l.isByte() || l.isIntValue()) &&
        (r.isBool() || r.isByte() || r.isIntValue())) {
        if (l.isBool() && r.isBool())
            return Value::boolVal(l.asBool() & r.asBool());

        if (l.isByte() && r.isByte())
            return Value::byteVal(l.asByte(false) & r.asByte(false));

        int64_t lhs = toType(ValueType::Int, l, false).asInt();
        int64_t rhs = toType(ValueType::Int, r, false).asInt();
        return Value::intVal(lhs & rhs);
    }

    throw std::invalid_argument("Operands must be bool, byte, int or dict");
}

Value roxal::bor(Value l, Value r)
{
    if (isSignal(l) || isSignal(r)) {
        return signalBinaryOp("bor",
                              [](Value a, Value b) { return bor(a, b); },
                              l, r);
    }

    if (isDict(l) && isDict(r)) {
        const ObjDict* ld = asDict(l);
        const ObjDict* rd = asDict(r);
        Value result { Value::dictVal() };

        auto lkeys = ld->keys();
        for (const auto& k : lkeys) {
            asDict(result)->store(k, ld->at(k));
        }

        auto rkeys = rd->keys();
        for (const auto& k : rkeys) {
            asDict(result)->store(k, rd->at(k));
        }
        return result;
    }

    if ((l.isBool() || l.isByte() || l.isIntValue()) &&
        (r.isBool() || r.isByte() || r.isIntValue())) {
        if (l.isBool() && r.isBool())
            return Value::boolVal(l.asBool() | r.asBool());

        if (l.isByte() && r.isByte())
            return Value::byteVal(l.asByte(false) | r.asByte(false));

        int64_t lhs = toType(ValueType::Int, l, false).asInt();
        int64_t rhs = toType(ValueType::Int, r, false).asInt();
        return Value::intVal(lhs | rhs);
    }

    throw std::invalid_argument("Operands must be bool, byte, int or dict");
}

Value roxal::bxor(Value l, Value r)
{
    if (isSignal(l) || isSignal(r)) {
        return signalBinaryOp("bxor",
                              [](Value a, Value b) { return bxor(a, b); },
                              l, r);
    }

    if ((l.isBool() || l.isByte() || l.isIntValue()) &&
        (r.isBool() || r.isByte() || r.isIntValue())) {
        if (l.isBool() && r.isBool())
            return Value::boolVal(l.asBool() ^ r.asBool());

        if (l.isByte() && r.isByte())
            return Value::byteVal(l.asByte(false) ^ r.asByte(false));

        int64_t lhs = toType(ValueType::Int, l, false).asInt();
        int64_t rhs = toType(ValueType::Int, r, false).asInt();
        return Value::intVal(lhs ^ rhs);
    }

    throw std::invalid_argument("Operands must be bool, byte or int");
}

Value roxal::bnot(Value v)
{
    if (isSignal(v)) {
        return signalUnaryOp("bnot", [](Value a) { return bnot(a); }, v);
    }

    if (v.isBool())
        return Value::boolVal(!v.asBool());
    if (v.isByte())
        return Value::byteVal(~v.asByte(false));
    if (v.isIntValue()) {
        int64_t val = v.asInt();
        return Value::intVal(~val);
    }

    throw std::invalid_argument("Operand must be bool, byte or int");
}



Value roxal::greater(Value l, Value r)
{
    if (isSignal(l) || isSignal(r)) {
        return signalBinaryOp("greater",
                              [](Value a, Value b) { return greater(a, b); },
                              l, r);
    }

    if (l.isNumber() && r.isNumber()) {
        ValueType resultType(binaryOpType(l,r));
        switch (resultType) {
            case ValueType::Int: return Value::boolVal(l.asInt() > r.asInt());
            case ValueType::Real: return Value::boolVal(l.asReal() > r.asReal());
            case ValueType::Byte: return Value::boolVal(l.asByte() > r.asByte());
            //... decimal
            default: return Value::falseVal();
        }
    }
    else if (isTensor(l) && isTensor(r)) {
        const ObjTensor* lt = asTensor(l);
        const ObjTensor* rt = asTensor(r);
        if (lt->shape() != rt->shape())
            throw std::invalid_argument("Tensor comparison requires tensors of same shape");
        return tensorEwTensorTensor(lt, rt, [](double a, double b) { return a > b ? 1.0 : 0.0; });
    }
    else if (isTensor(l) && r.isNumber()) {
        const double s = scalarOf(r);
        return tensorEwMap(asTensor(l), [s](double a) { return a > s ? 1.0 : 0.0; });
    }
    else if (l.isNumber() && isTensor(r)) {
        const double s = scalarOf(l);
        return tensorEwMap(asTensor(r), [s](double a) { return s > a ? 1.0 : 0.0; });
    }
    else if (l.isObj() && r.isObj()) {
        if (isString(l) && isString(r)) {
            auto lstr = asStringObj(l);
            auto rstr = asStringObj(r);

            // if lhs & rhs are the same string, one is not greater than the other
            if (lstr->hash == rstr->hash)
                return Value::falseVal();

            return Value::boolVal(lstr->s.compareCodePointOrder(rstr->s) > 0);
        }
    }
    throw std::invalid_argument("Invalid arguments to greater operator - "+l.typeName()+" and "+r.typeName());
}


Value roxal::less(Value l, Value r)
{
    if (isSignal(l) || isSignal(r)) {
        return signalBinaryOp("less",
                              [](Value a, Value b) { return less(a, b); },
                              l, r);
    }

    if (l.isNumber() && r.isNumber()) {
        ValueType resultType(binaryOpType(l,r));
        switch (resultType) {
            case ValueType::Int: return Value::boolVal(l.asInt() < r.asInt());
            case ValueType::Real: return Value::boolVal(l.asReal() < r.asReal());
            case ValueType::Byte: return Value::boolVal(l.asByte() < r.asByte());
            //... decimal
            default: return Value::falseVal();
        }
    }
    else if (isTensor(l) && isTensor(r)) {
        const ObjTensor* lt = asTensor(l);
        const ObjTensor* rt = asTensor(r);
        if (lt->shape() != rt->shape())
            throw std::invalid_argument("Tensor comparison requires tensors of same shape");
        return tensorEwTensorTensor(lt, rt, [](double a, double b) { return a < b ? 1.0 : 0.0; });
    }
    else if (isTensor(l) && r.isNumber()) {
        const double s = scalarOf(r);
        return tensorEwMap(asTensor(l), [s](double a) { return a < s ? 1.0 : 0.0; });
    }
    else if (l.isNumber() && isTensor(r)) {
        const double s = scalarOf(l);
        return tensorEwMap(asTensor(r), [s](double a) { return s < a ? 1.0 : 0.0; });
    }
    else if (l.isObj() && r.isObj()) {
        if (isString(l) && isString(r)) {
            auto lstr = asStringObj(l);
            auto rstr = asStringObj(r);

            // if lhs & rhs are the same string, one is not less than the other
            if (lstr->hash == rstr->hash)
                return Value::falseVal();

            return Value::boolVal(lstr->s.compareCodePointOrder(rstr->s) < 0);
        }
    }
    throw std::invalid_argument("Invalid arguments to less operator - "+l.typeName()+" and "+r.typeName());
}


Value roxal::greaterEqual(Value l, Value r)
{
    if (isSignal(l) || isSignal(r)) {
        return signalBinaryOp("greaterEqual",
                              [](Value a, Value b) { return greaterEqual(a, b); },
                              l, r);
    }

    if (l.isNumber() && r.isNumber()) {
        ValueType resultType(binaryOpType(l,r));
        switch (resultType) {
            case ValueType::Int: return Value::boolVal(l.asInt() >= r.asInt());
            case ValueType::Real: return Value::boolVal(l.asReal() >= r.asReal());
            case ValueType::Byte: return Value::boolVal(l.asByte() >= r.asByte());
            default: return Value::falseVal();
        }
    }
    else if (isTensor(l) && isTensor(r)) {
        const ObjTensor* lt = asTensor(l);
        const ObjTensor* rt = asTensor(r);
        if (lt->shape() != rt->shape())
            throw std::invalid_argument("Tensor comparison requires tensors of same shape");
        return tensorEwTensorTensor(lt, rt, [](double a, double b) { return a >= b ? 1.0 : 0.0; });
    }
    else if (isTensor(l) && r.isNumber()) {
        const double s = scalarOf(r);
        return tensorEwMap(asTensor(l), [s](double a) { return a >= s ? 1.0 : 0.0; });
    }
    else if (l.isNumber() && isTensor(r)) {
        const double s = scalarOf(l);
        return tensorEwMap(asTensor(r), [s](double a) { return s >= a ? 1.0 : 0.0; });
    }
    else if (l.isObj() && r.isObj()) {
        if (isString(l) && isString(r)) {
            auto lstr = asStringObj(l);
            auto rstr = asStringObj(r);
            return Value::boolVal(lstr->s.compareCodePointOrder(rstr->s) >= 0);
        }
    }
    throw std::invalid_argument("Invalid arguments to greaterEqual operator - "+l.typeName()+" and "+r.typeName());
}


Value roxal::lessEqual(Value l, Value r)
{
    if (isSignal(l) || isSignal(r)) {
        return signalBinaryOp("lessEqual",
                              [](Value a, Value b) { return lessEqual(a, b); },
                              l, r);
    }

    if (l.isNumber() && r.isNumber()) {
        ValueType resultType(binaryOpType(l,r));
        switch (resultType) {
            case ValueType::Int: return Value::boolVal(l.asInt() <= r.asInt());
            case ValueType::Real: return Value::boolVal(l.asReal() <= r.asReal());
            case ValueType::Byte: return Value::boolVal(l.asByte() <= r.asByte());
            default: return Value::falseVal();
        }
    }
    else if (isTensor(l) && isTensor(r)) {
        const ObjTensor* lt = asTensor(l);
        const ObjTensor* rt = asTensor(r);
        if (lt->shape() != rt->shape())
            throw std::invalid_argument("Tensor comparison requires tensors of same shape");
        return tensorEwTensorTensor(lt, rt, [](double a, double b) { return a <= b ? 1.0 : 0.0; });
    }
    else if (isTensor(l) && r.isNumber()) {
        const double s = scalarOf(r);
        return tensorEwMap(asTensor(l), [s](double a) { return a <= s ? 1.0 : 0.0; });
    }
    else if (l.isNumber() && isTensor(r)) {
        const double s = scalarOf(l);
        return tensorEwMap(asTensor(r), [s](double a) { return s <= a ? 1.0 : 0.0; });
    }
    else if (l.isObj() && r.isObj()) {
        if (isString(l) && isString(r)) {
            auto lstr = asStringObj(l);
            auto rstr = asStringObj(r);
            return Value::boolVal(lstr->s.compareCodePointOrder(rstr->s) <= 0);
        }
    }
    throw std::invalid_argument("Invalid arguments to lessEqual operator - "+l.typeName()+" and "+r.typeName());
}


Value roxal::equal(Value l, Value r, bool strict)
{
    if (isSignal(l) || isSignal(r)) {
        return signalBinaryOp("equal",
                              [strict](Value a, Value b) { return equal(a, b, strict); },
                              l, r);
    }

    return Value::boolVal(l.equals(r, strict));
}


Value roxal::notEqual(Value l, Value r, bool strict)
{
    if (isSignal(l) || isSignal(r)) {
        return signalBinaryOp("notEqual",
                              [strict](Value a, Value b) { return notEqual(a, b, strict); },
                              l, r);
    }

    return Value::boolVal(!l.equals(r, strict));
}


std::string roxal::toString(const Value& v)
{
    if (v.isInt())
        return std::to_string(v.asInt());
    else if (v.isReal())
        return format("%g", v.asReal());
    else if (v.isByte())
        return std::to_string(v.asByte());
    else if (v.isBool())
        return v.asBool() ? "true" : "false";
    else if (v.isEnum()) {
        // lookup the enum type
        uint16_t enumTypeId = v.enumTypeId();
        auto enumIt = ObjObjectType::enumTypes.find(enumTypeId);
        if (enumIt == ObjObjectType::enumTypes.end())
            throw std::runtime_error("unknown enum type id: "+std::to_string(enumTypeId)+" value is "+std::to_string(v.asEnum()));
        ObjObjectType* enumTypeObj = enumIt->second;
        for(const auto& enumHashLabelValue : enumTypeObj->enumLabelValues) {
            const auto& labelValue {enumHashLabelValue.second };
            if (labelValue.second.asEnum() == v.asEnum())
                return toUTF8StdString(labelValue.first);
        }
        return ""; // throw? return default enum value?
    }
    else if (v.isType())
        return to_string(v.asType());
    else if (v.isNil())
        return "nil";
    else if (v.isObj())
        return objToString(v);
    throw std::runtime_error("unimplemented toString() for type:"+v.typeName());
}


std::ostream& roxal::operator<<(std::ostream& out, const Value& v)
{
    out << toString(v);
    return out;
}

namespace {

// After a ValueType::Type byte, writeValue() writes how the type follows: 0 a
// builtin value type, 1 a type object written out, 2 a module in a .roc's link
// table, and these two, by name.
constexpr uint8_t BuiltinModuleRefTag = 3;   // a builtin module
constexpr uint8_t BuiltinTypeRefTag = 4;     // a type a builtin module exports

void writeName(std::ostream& out, const ustring& name)
{
    const std::string utf8 = toUTF8StdString(name);
    const uint32_t len = static_cast<uint32_t>(utf8.size());
    out.write(reinterpret_cast<const char*>(&len), 4);
    out.write(utf8.data(), len);
}

ustring readName(std::istream& in)
{
    uint32_t len = 0;
    in.read(reinterpret_cast<char*>(&len), 4);
    std::string utf8(len, '\0');
    if (len)
        in.read(utf8.data(), len);
    if (!in)
        throw std::runtime_error("readValue: unable to read a builtin module reference");
    return ustring::fromUTF8(utf8);
}

} // namespace

void roxal::writeValue(std::ostream& out, const Value& v, roxal::ptr<SerializationContext> ctx)
{
    bool useCtx = ctx != nullptr;
    if(!ctx) ctx = make_ptr<SerializationContext>();
#ifdef ROXAL_COMPUTE_SERVER
    auto* netCtx = dynamic_cast<NetworkSerializationContext*>(ctx.get());
#else
    auto* netCtx = static_cast<SerializationContext*>(nullptr);
#endif
    if (isForeignPtr(v))
        throw std::runtime_error("Cannot serialize foreign pointers");

    if (isFuture(v)) {
        Value resolved = v;
        if (!resolved.resolveFuture()) {
            // resolveFuture has already raised the Roxal-level exception via
            // vm.raiseException, but we must not return silently — that would
            // leave the output stream missing this value and desynchronise
            // the eventual readValue. Throw a C++ runtime_error so the
            // surrounding native-call wrapper sets ok=false (its existing
            // catch) and the Roxal exception that resolveFuture already set
            // up propagates to user code.
            throw std::runtime_error("writeValue: future resolution raised an exception");
        }
        writeValue(out, resolved, ctx);
        return;
    }

#ifdef ROXAL_COMPUTE_SERVER
    if (netCtx && isActorInstance(v)) {
        auto* actor = asActorInstance(v);
        int64_t actorId = 0;

        bool canForwardAsRemote = false;
        if (actor->isRemote) {
            auto remoteConn = actor->remoteConn.lock();
            canForwardAsRemote = (remoteConn != nullptr && remoteConn.get() == netCtx->conn);
        }

        if (canForwardAsRemote) {
            actorId = actor->remoteActorId;
        } else {
            auto it = netCtx->localActorToForeignId.find(actor);
            if (it != netCtx->localActorToForeignId.end()) {
                actorId = it->second;
            } else {
                actorId = netCtx->conn->registerLocalActor(v);
                netCtx->localActorToForeignId[actor] = actorId;
                netCtx->foreignIdToLocalActor[actorId] = actor;
            }
        }

        uint8_t marker = ComputeActorRefMarker;
        out.write(reinterpret_cast<char*>(&marker), 1);
        out.write(reinterpret_cast<char*>(&actorId), sizeof(actorId));
        writeValue(out, actor->instanceType, ctx);
        return;
    }

    if (netCtx && isSignal(v)) {
        throw std::runtime_error(
                "Remote actor calls do not support signal values; pass signal.value or another sampled value instead.");
    }
#endif

    auto writeObjWithRef = [&](Obj* o){
        uint8_t flag = 1;
        uint64_t id = 0;
        if(useCtx) {
            auto it = ctx->objToId.find(o);
            if(it != ctx->objToId.end()) {
                flag = 0; id = it->second;
            } else {
                flag = 1; id = ctx->nextId++; ctx->objToId[o] = id;
            }
        }
        out.write(reinterpret_cast<char*>(&flag),1);
        out.write(reinterpret_cast<char*>(&id),8);
        if(flag==1)
            o->write(out, ctx);
    };

    if (v.isBoxed()) {
        uint8_t type = static_cast<uint8_t>(ValueType::Boxed);
        out.write(reinterpret_cast<char*>(&type), 1);
        writeObjWithRef(v.asObj());
        return;
    }

    uint8_t type = static_cast<uint8_t>(v.type());
    out.write(reinterpret_cast<char*>(&type), 1);
// if (v.type() == ValueType::Actor) std::cout << "writing actor" << std::endl;//!!!!
// assert(type != static_cast<uint8_t>(ValueType::Actor));//!!!!
    switch(v.type()) {
        case ValueType::Nil:
            break;
        case ValueType::Bool: {
            uint8_t b = v.asBool();
            out.write(reinterpret_cast<char*>(&b),1);
            break; }
        case ValueType::Byte: {
            uint8_t b = v.asByte();
            out.write(reinterpret_cast<char*>(&b),1);
            break; }
        case ValueType::Int: {
            int32_t i = v.asInt();
            out.write(reinterpret_cast<char*>(&i),4);
            break; }
        case ValueType::Real: {
            double d = v.asReal();
            out.write(reinterpret_cast<char*>(&d),8);
            break; }
        case ValueType::Enum: {
            int16_t val = v.asEnum();
            uint16_t id = v.enumTypeId();
            out.write(reinterpret_cast<char*>(&val),2);
            out.write(reinterpret_cast<char*>(&id),2);
            break; }
        case ValueType::Type: {
            if (ctx->link != nullptr && v.isObj() && isModuleType(v)) {
                // A module in a .roc: by reference into the file's dependency
                // table (see SerializationContext::ModuleLinkTable), never by
                // value.
                uint32_t index = SerializationContext::ModuleLinkSelf;
                if (!(ctx->link->self.isObj() && ctx->link->self.asObj() == v.asObj())) {
                    bool found = false;
                    for (size_t i = 0; i < ctx->link->deps.size(); ++i) {
                        const Value& dep = ctx->link->deps[i];
                        if (dep.isObj() && dep.asObj() == v.asObj()) {
                            index = static_cast<uint32_t>(i);
                            found = true;
                            break;
                        }
                    }
                    if (!found) {
                        const ObjModuleType* m = asModuleType(v);
                        throw std::runtime_error("module cache: module '"
                            + toUTF8StdString(m->fullName.isEmpty() ? m->name : m->fullName)
                            + "' is not a dependency of the module being cached");
                    }
                }
                uint8_t refTag = 2;
                out.write(reinterpret_cast<char*>(&refTag), 1);
                out.write(reinterpret_cast<char*>(&index), 4);
                break;
            }
            if (ctx->link == nullptr && v.isObj()) {
                // A builtin module, or a builtin module's type, by name: its
                // native functions can't be serialized, and the reader (the
                // other end of a compute connection) has its own.
                auto known = ctx->builtinRefs.find(v.asObj());
                if (known == ctx->builtinRefs.end()) {
                    const auto ref = builtinRefOf(v);
                    known = ctx->builtinRefs.emplace(v.asObj(),
                        ref ? std::make_pair(ref->module, ref->symbol)
                            : std::make_pair(ustring(), ustring())).first;
                }
                const auto& [module, symbol] = known->second;
                if (!module.isEmpty()) {
                    uint8_t refTag = symbol.isEmpty() ? BuiltinModuleRefTag : BuiltinTypeRefTag;
                    out.write(reinterpret_cast<char*>(&refTag), 1);
                    writeName(out, module);
                    if (refTag == BuiltinTypeRefTag)
                        writeName(out, symbol);
                    break;
                }
            }
            uint8_t isObjType = v.isObj() ? 1 : 0;
            out.write(reinterpret_cast<char*>(&isObjType), 1);
            if (isObjType) {
                writeObjWithRef(v.asObj());
            } else {
                uint8_t tv = static_cast<uint8_t>(v.asType());
                out.write(reinterpret_cast<char*>(&tv), 1);
            }
            break;
        }
        case ValueType::String:
        case ValueType::Range:
        case ValueType::List:
        case ValueType::Dict:
        case ValueType::Vector:
        case ValueType::Matrix:
        case ValueType::Orient:
        case ValueType::Tensor:
        case ValueType::Signal:
        case ValueType::Object:
        case ValueType::Actor:
        case ValueType::Function:
        case ValueType::Closure:
        case ValueType::Upvalue:
            writeObjWithRef(v.asObj());
            break;
        default:
            throw std::runtime_error("writeValue: unsupported type " + v.typeName());
    }
}

Value roxal::readValue(std::istream& in, roxal::ptr<SerializationContext> ctx)
{
    bool useCtx = ctx != nullptr;
    if(!ctx) ctx = make_ptr<SerializationContext>();
#ifdef ROXAL_COMPUTE_SERVER
    auto* netCtx = dynamic_cast<NetworkSerializationContext*>(ctx.get());
#else
    auto* netCtx = static_cast<SerializationContext*>(nullptr);
#endif
    uint8_t typeByte;
    if(!in.read(reinterpret_cast<char*>(&typeByte),1))
        throw std::runtime_error("readValue: unable to read type");

#ifdef ROXAL_COMPUTE_SERVER
    if (typeByte == ComputeActorRefMarker) {
        int64_t actorId = 0;
        in.read(reinterpret_cast<char*>(&actorId), sizeof(actorId));
        if (!in)
            throw std::runtime_error("readValue: unable to read network actor id");

        Value typeVal = readValue(in, ctx);

        if (!netCtx || netCtx->conn == nullptr)
            throw std::runtime_error("readValue: network actor ref requires NetworkSerializationContext");

        // Resolve the deserialized type to the canonical registered instance so that
        // pointer-identity type checks (isSubtypeOf) work correctly.
        typeVal = resolveCanonicalSerializedObjectType(typeVal);

        auto existing = netCtx->foreignIdToLocalActor.find(actorId);
        if (existing != netCtx->foreignIdToLocalActor.end())
            return Value::objRef(const_cast<Obj*>(existing->second));

        Value localActor = netCtx->conn->resolveLocalActor(actorId);
        if (localActor.isNonNil()) {
            netCtx->foreignIdToLocalActor[actorId] = localActor.asObj();
            return localActor;
        }

        Value proxy = makeRemoteActor(typeVal, actorId,
                                      ptr<ComputeConnection>(netCtx->conn->shared_from_this()));
        netCtx->foreignIdToLocalActor[actorId] = proxy.asObj();
        return proxy;
    }
#endif

    ValueType t = static_cast<ValueType>(typeByte);
    auto readObjWithRef = [&](auto objMaker){
        uint8_t flag; in.read(reinterpret_cast<char*>(&flag),1);
        uint64_t id;  in.read(reinterpret_cast<char*>(&id),8);
        Obj* obj = nullptr;
        if(useCtx && flag==0){
            auto it = ctx->idToObj.find(id);
            if(it==ctx->idToObj.end()) throw std::runtime_error("Unknown object ref id");
            return Value::objRef(it->second);
        }
        obj = objMaker();
        // Take the caller's reference up front so the object is rooted for the
        // duration of read(): idToObj is non-owning, so without the retained
        // trace root a concurrent collection mid-read would sweep it.
        Value owned = Value::objRef(obj);
        if(useCtx) {
            ctx->idToObj[id] = obj;
            ctx->retained.push_back(owned);
        }
        obj->read(in, ctx);
        return owned;
    };

    // Many cached objects need to be reconstructed as fresh allocations so the
    // GC owns them and they can participate in interning/lookups safely.  This
    // helper creates the placeholder, registers it with the serialization
    // context, then lets the object load its payload.
    auto readOwnedObject = [&](auto&& valueFactory) -> Value {
        uint8_t flag; in.read(reinterpret_cast<char*>(&flag), 1);
        uint64_t id;  in.read(reinterpret_cast<char*>(&id), 8);
        if (useCtx && flag == 0) {
            auto it = ctx->idToObj.find(id);
            if (it == ctx->idToObj.end())
                throw std::runtime_error("Unknown object ref id");
            return Value::objRef(it->second);
        }

        Value owned = valueFactory();
        Obj* obj = owned.asObj();
        if (useCtx) {
            ctx->idToObj[id] = obj;
            ctx->retained.push_back(owned);   // strong hold for the whole read
        }
        obj->read(in, ctx);
        return owned;
    };

    if (t == ValueType::Boxed) {
        Value boxedVal { Value::boolVal(false) };
        boxedVal.box(); // now a reference to ObjPrimitive
        return readObjWithRef([=]{ return static_cast<Obj*>(asObjPrimitive(boxedVal)); });
    }

    switch(t) {
        case ValueType::Nil:
            return Value::nilVal();
        case ValueType::Bool: {
            uint8_t b; in.read(reinterpret_cast<char*>(&b),1);
            return Value::boolVal(b!=0); }
        case ValueType::Byte: {
            uint8_t b; in.read(reinterpret_cast<char*>(&b),1);
            return Value::byteVal(b); }
        case ValueType::Int: {
            int32_t i; in.read(reinterpret_cast<char*>(&i),4);
            return Value::intVal(i); }
        case ValueType::Real: {
            double d; in.read(reinterpret_cast<char*>(&d),8);
            return Value::realVal(d); }
        case ValueType::Enum: {
            int16_t val; uint16_t id;
            in.read(reinterpret_cast<char*>(&val),2);
            in.read(reinterpret_cast<char*>(&id),2);
            return Value::enumVal(val, id); }
        case ValueType::Type: {
            uint8_t isObjType;
            in.read(reinterpret_cast<char*>(&isObjType), 1);
            if (!in)
                throw std::runtime_error("readValue: unable to read type object discriminator");

            if (isObjType == 0) {
                uint8_t subType;
                in.read(reinterpret_cast<char*>(&subType), 1);
                if (!in)
                    throw std::runtime_error("readValue: unable to read builtin type tag");
                return Value::typeVal(static_cast<ValueType>(subType));
            }
            if (isObjType == 2) {
                // module reference (see the matching branch in writeValue)
                uint32_t index = 0;
                in.read(reinterpret_cast<char*>(&index), 4);
                if (!in)
                    throw std::runtime_error("readValue: unable to read module reference");
                if (!ctx->link)
                    throw std::runtime_error("readValue: module reference outside a module cache");
                Value resolved = index == SerializationContext::ModuleLinkSelf
                                     ? ctx->link->self
                                     : (index < ctx->link->deps.size() ? ctx->link->deps[index]
                                                                        : Value::nilVal());
                if (!isModuleType(resolved))
                    throw std::runtime_error("readValue: unresolved module reference");
                return resolved;
            }
            if (isObjType == BuiltinModuleRefTag || isObjType == BuiltinTypeRefTag) {
                // a builtin module or a builtin module's type, by name (see writeValue)
                const ustring moduleName = readName(in);
                Value module = VM::instance().getBuiltinModuleType(moduleName);
                if (!isModuleType(module))
                    throw std::runtime_error("readValue: builtin module '" + toUTF8StdString(moduleName)
                                             + "' isn't available here");
                if (isObjType == BuiltinModuleRefTag)
                    return module;
                const ustring symbol = readName(in);
                auto type = asModuleType(module)->vars.load(symbol);
                if (!type.has_value() || !(isObjectType(type.value()) || isEnumType(type.value())))
                    throw std::runtime_error("readValue: builtin module '" + toUTF8StdString(moduleName)
                                             + "' has no type '" + toUTF8StdString(symbol) + "'");
                return type.value();
            }

            uint8_t flag;
            in.read(reinterpret_cast<char*>(&flag), 1);
            uint64_t id;
            in.read(reinterpret_cast<char*>(&id), 8);
            if (!in)
                throw std::runtime_error("readValue: unable to read type object reference id");

            if (useCtx && flag == 0) {
                auto it = ctx->idToObj.find(id);
                if (it == ctx->idToObj.end())
                    throw std::runtime_error("Unknown type object ref id");
                return Value::objRef(it->second);
            }

            uint8_t subType;
            in.read(reinterpret_cast<char*>(&subType), 1);
            if (!in)
                throw std::runtime_error("readValue: unable to read type object tag");

            Value owned;
            ValueType tv = static_cast<ValueType>(subType);
            switch (tv) {
                case ValueType::Object:
                    owned = Value::objectTypeVal(ustring(), false, false, false);
                    break;
                case ValueType::Actor:
                    owned = Value::objectTypeVal(ustring(), true, false, false);
                    break;
                case ValueType::Enum:
                    owned = Value::objectTypeVal(ustring(), false, false, true);
                    break;
                case ValueType::Module:
                    owned = Value::moduleTypeVal(ustring());
                    break;
                default:
                    owned = Value::typeSpecVal(tv);
                    break;
            }

            in.putback(static_cast<char>(subType));

            Obj* obj = owned.asObj();
            if (useCtx) {
                ctx->idToObj[id] = obj;
                ctx->retained.push_back(owned);
            }
            obj->read(in, ctx);
            Value resolved = owned;
#ifdef ROXAL_COMPUTE_SERVER
            resolved = resolveCanonicalSerializedObjectType(owned);
            if (useCtx && resolved.isObj()) {
                ctx->idToObj[id] = resolved.asObj();
                ctx->retained.push_back(resolved);
            }
#endif
            return resolved;
        }
        case ValueType::String: {
            return readOwnedObject([&](){
#ifdef DEBUG_BUILD
                auto stringObj = newObj<ObjString>("readValue:string", __FILE__, __LINE__);
#else
                auto stringObj = newObj<ObjString>();
#endif
                return Value::objVal(std::move(stringObj));
            });
        }
        case ValueType::Range: {
            return readOwnedObject([&](){ return Value::rangeVal(Value::intVal(0), Value::intVal(0), Value::intVal(1), false); });
        }
        case ValueType::List: {
            return readOwnedObject([&](){ return Value::listVal(); });
        }
        case ValueType::Dict: {
            return readOwnedObject([&](){ return Value::dictVal(); });
        }
        case ValueType::Vector: {
            return readOwnedObject([&](){ return Value::vectorVal(); });
        }
        case ValueType::Matrix: {
            return readOwnedObject([&](){ return Value::matrixVal(); });
        }
        case ValueType::Tensor: {
            return readOwnedObject([&](){ return Value::tensorVal(); });
        }
        case ValueType::Orient: {
            return readOwnedObject([&](){ return Value::orientVal(); });
        }
        case ValueType::Signal: {
            return readOwnedObject([&](){ return Value::signalVal(nullptr); });
        }
        case ValueType::Object: {
            uint8_t flag; in.read(reinterpret_cast<char*>(&flag),1);
            uint64_t id;  in.read(reinterpret_cast<char*>(&id),8);
            if(useCtx && flag==0) {
                auto it = ctx->idToObj.find(id);
                if(it==ctx->idToObj.end()) throw std::runtime_error("Unknown object ref id");
                return Value::objRef(it->second);
            }
            Value typeVal = readValue(in, ctx);
#ifdef ROXAL_COMPUTE_SERVER
            typeVal = resolveCanonicalSerializedObjectType(typeVal);
#endif
            ObjObjectType* t = asObjectType(typeVal);
            debug_assert_msg(!t->isActor, "Expected object type for deserialization");
            // Bare instance: every property comes from the stream (no defaults evaluated)
            Value objVal = Value::objVal(ObjectInstance::newBare(typeVal));
            ObjectInstance* obj = asObjectInstance(objVal);
            if (useCtx) {
                ctx->idToObj[id] = obj;
                ctx->retained.push_back(objVal);
            }
            uint32_t count; in.read(reinterpret_cast<char*>(&count),4);
            for(uint32_t i=0;i<count;i++) {
                int32_t h; in.read(reinterpret_cast<char*>(&h),4);
                Value v = readValue(in, ctx);
                auto& slot = obj->propertySlot(h);
                slot.clearSignal();
                slot.value = v;
            }
            return objVal;
        }
        case ValueType::Actor: {
            uint8_t flag; in.read(reinterpret_cast<char*>(&flag),1);
            uint64_t id;  in.read(reinterpret_cast<char*>(&id),8);
            if(useCtx && flag==0) {
                auto it = ctx->idToObj.find(id);
                if(it==ctx->idToObj.end()) throw std::runtime_error("Unknown actor ref id");
                return Value::objRef(it->second);
            }

            auto actorHolder = newActorInstance(ActorInstance::UninitializedTag{});
            ActorInstance* obj = actorHolder.get();
            Value objVal = Value::objVal(std::move(actorHolder));
            if(useCtx) {
                ctx->idToObj[id] = obj;
                ctx->retained.push_back(objVal);
            }

            Value typeVal = readValue(in, ctx);
#ifdef ROXAL_COMPUTE_SERVER
            typeVal = resolveCanonicalSerializedObjectType(typeVal);
#endif
            ObjObjectType* t = asObjectType(typeVal);
            debug_assert_msg(t->isActor, "Expected actor type for deserialization");
            obj->initialize(typeVal);
            uint32_t count; in.read(reinterpret_cast<char*>(&count),4);
            obj->clearProperties();
            for(uint32_t i=0;i<count;i++) {
                int32_t h; in.read(reinterpret_cast<char*>(&h),4);
                Value v = readValue(in, ctx);
                auto& slot = obj->propertySlot(h);
                slot.clearSignal();
                slot.value = v;
            }
            ptr<Thread> newThread = Thread::create(VM::currentOrDefaultDomain(), ThreadKind::Actor);
            // Keep the thread alive by registering it with the VM.  Without
            // this the Thread object would be destroyed immediately after
            // deserialization, causing std::terminate since the underlying
            // std::thread is still joinable.
            VM::instance().registerThread(newThread);
            obj->thread = newThread;
            newThread->act(objVal);
            return objVal;
        }
        case ValueType::Function: {
            return readOwnedObject([&](){
                return Value::functionVal(ustring(), ustring(), ustring(), ustring());
            });
        }
        case ValueType::Closure: {
            // Both ObjClosure and ObjOverloadSet flow through ValueType::Closure
            // (ObjOverloadSet::valueType() returns Closure so first-class
            // references stay transparent). Discriminate by peeking the
            // per-object type tag that ObjClosure::write / ObjOverloadSet::write
            // both place as the first byte of their payload.
            uint8_t flag; in.read(reinterpret_cast<char*>(&flag),1);
            uint64_t id;  in.read(reinterpret_cast<char*>(&id),8);
            if (useCtx && flag == 0) {
                auto it = ctx->idToObj.find(id);
                if (it == ctx->idToObj.end())
                    throw std::runtime_error("Unknown object ref id");
                return Value::objRef(it->second);
            }
            // Peek the obj-type tag without consuming it.
            auto pos = in.tellg();
            uint8_t typeTag;
            if (!in.read(reinterpret_cast<char*>(&typeTag),1))
                throw std::runtime_error("readValue: unable to peek obj-type tag");
            in.seekg(pos);

            Value owned;
            if (typeTag == static_cast<uint8_t>(ObjType::OverloadSet)) {
                owned = Value::objVal(newOverloadSetObj(ustring()));
            } else {
                Value func { Value::functionVal(ustring(), ustring(), ustring(), ustring()) };
                owned = Value::closureVal(func);
            }
            Obj* obj = owned.asObj();
            if (useCtx) {
                ctx->idToObj[id] = obj;
                ctx->retained.push_back(owned);
            }
            obj->read(in, ctx);
            return owned;
        }
        case ValueType::Upvalue: {
            return readOwnedObject([&](){ return Value::upvalueVal(nullptr); });
        }
        default:
            throw std::runtime_error("readValue: unsupported type " + std::to_string(static_cast<int>(t)));
    }
}


SpinLock VariablesMap::globalsLock {};
VariablesMap::VarsMap VariablesMap::globals {};




#ifdef DEBUG_BUILD
void Value::testPrimitiveValues()
{
    #define bin64(v) std::bitset<64>(v)
    #define bin64v(v) std::bitset<64>(v.getVal())

    #ifdef NAN_TAGGING
    assert(sizeof(Value) == 64/8);
    #endif

    Value n {};
    assert(n.isNil());
    assert(!n.isBool());
    assert(!n.isInt());
    assert(!n.isReal());
    assert(!n.isObj());

    Value t(true);
    assert(t.isBool());
    assert(!t.isNil());
    assert(!t.isInt());
    assert(!t.isReal());
    assert(!t.isObj());
    assert(t.asBool() == true);
    Value f(false);
    assert(f.isBool());
    assert(!f.isNil());
    assert(!f.isInt());
    assert(!f.isReal());
    assert(!f.isObj());
    assert(f.asBool() == false);

    Value i1(1);
    assert(i1.isInt());
    assert(!i1.isNil());
    assert(!i1.isBool());
    assert(!i1.isReal());
    assert(!i1.isObj());
    assert(i1.asInt() == 1);

    i1 = Value(7);
    assert(i1.isInt());
    assert(i1.asInt() == 7);

    #undef bin64
    #undef bin64v
}
#endif
