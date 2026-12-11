# Roxal for Software Developers

A quick overview of the Roxal language for existing software developers.

## Syntax

The superficial syntax is similar to Python: blocks are indicated using indentation.  A statement introducing a new block ends with a colon.

<!-- markdown does not have syntax coloring for roxal, but php gives reasonable coloring and also uses // and # for comments -->

```php
  if somehing:
    print('something is true')  // C++-style comment

  print('always print')         # Python-style comment
```

Like Python/Java/Ruby and other languages, there is a distinction between by-value builtin types and by-reference types.  The builtin types are:

Value types:

  * `nil`  - non-reference (aka null, nullptr)
  * `bool` - boolean (true, false)
  * `byte` - numeric 0..255
  * `int`  - signed 64bit
  * `real` - IEEE 64bit float (aka C double)
  * `decimal` - (unimplemented) fixed point (designed for no roundoff error for fractions in base 10)
  * `enum` - enumerated int labelled (similar to C)
  * `vector` - [number number number] - arbitrary n dim real scalar elements (accepts quantity elements, extracting SI values)
  * `matrix` - [num num num; num num num] - arbitrary n x m dim real scalar elements (can use newline between rows in literals)
  * `orient` - 3D orientation (backed by unit quaternion; see orient section below)
  * `tensor` - multi-dimensional array with arbitrary shape (see tensor section below)

Reference types:
  * `string` - Unicode (UTF-8) (literals are interned)
    * Single quoted `'like this'` or double quoted `"like this"` or triple quoted `"""like this"""` (which may span lines)
    * Double- and triple-quoted strings interpolate: a `{}` placeholder holds any single-line Roxal expression, parsed by the ordinary grammar. Single-quoted strings never interpolate, so they are the way to write text containing braces.
      ```
      "sum={a + b}"  "cmp={a != nil}"  "call={obj.method(2)}"  "group={(a + b) * c}"
      "lookup={record['name']}"  "matrix element={mat[row, 2]}"  "list={[a, b]}"
      ```
    * Write `\{` for a literal brace (`{{` and `}}` also work)
  * `list` - [list, of, values] - heterogeneous
    * A list that holds only `byte` values is stored packed (one byte per element) transparently, rather than boxed, making it an efficient blob for binary data.
  * `dict` - {key:value,key2:value2} - heterogeneous (hash, map)
    * insertion order preserved
  * `object` - user-defined object type (aka class)
  * `actor` - user-defined actor type (similar to object type)

Other internal & advanced types:
  * `range`, `event`, `signal`, `exception`, `function`, `closure`, `future`, `type`

### Type conversions

There are two sets of rules for what type conversions are automatic - strict and non-strict.  By default, module scope (e.g. file level) is non-strict and most values will be automatically converted into other required types for convenience.

Some non-strict automatic conversions: (see conversions.md for details):
  * bool → numeric (except enum)
  * numeric → differently sized numeric, bool (0 is false)
  * string → numeric, enum (its label)
  * most values → string
  * object instance → dict (of public member variables)

Function body scope is strict by default.  To convert types in strict context, casting/constructor syntax is required. e.g. `byte(5)`, `string(6)`.  Most automatic convenience conversions available in non-strict context can be used with explicit construction in strict context.
(strict vs non-strict can be controlled with the `@strict` and `@nonstrict` annotations; see Annotations below)

**User-defined conversions** can be declared via `operator <type>()` methods on object types (see Operator Overloading section).  By default, user-defined conversions require explicit invocation (e.g., `string(obj)`).  Mark the method with the `implicit` modifier (placed inline before `func`/`proc`, after `private` if present) to allow implicit invocation:

| Form | Non-strict | Strict |
|------|-----------|--------|
| *(none)* | Explicit only | Explicit only |
| `implicit` | Implicit OK | Implicit OK |

**Constructor auto-conversion:** When a typed variable expects type `T` and receives a value of type `S`, if `T` has an `implicit` constructor (`init`) with exactly one required parameter, `T(value)` is called automatically.  Constructors are explicit by default — mark with `implicit` to enable auto-conversion.

## Variables

Variables are declared with `var`:

```php
var i :int  // variable i is an int (can't reassign to another type)
var b :byte = 5 // b has initial value 5
var s = "hello" // the type is optional, s can be reassigned to another type later
l = [1,2,3]     // var is optional in non-strict (e.g. file/module context)
```

## Functions and Procedures

Functions are declared with the `func` keyword.  A procedure (`proc`) is a function that has no return value.

```php
func sq(x):
  return x*x

proc show(s):
  print(s)

print(sq(2)) // 4
show('hello world') // output "hello world"
```

Advanced: Functions are 'first class' values, hence can be assigned, passed as parameters to other functions etc.  (object methods can also be used as functions and automatically bind the receiver instance)

```php
func f(x,y):
  return x+y

g = f
print(g(1,2)) // 3

value = 7

func h():
  func i(): // local func (like local var)
    return value  // captures value var in closure
  return i  // return a function

j = h() // j is function i
value = 8
print(j()) // 8
```

#### Lambdas (Lambda functions)

A Lambda is just an anonymous (unnamed) function, declared as a single expression (no `return` keyword):
```php
var f = func(a): a+1

func call_and_print(f,a):
  print(f(a))

call_and_print(f,2) // print 3

call_and_print(func (a): a+1, 5) // print 6
```

### Assignments

Like most programming languages, `=` is used for assignment (unlike in mathematics, where it means equality).
This works as you'd expect for value types.  For reference types, the references are usually being assigned.

```php
i = 1 // int is a value type
j = i // j now has value 1
i = 2
print(j) // j is still 1

l = [1,2,3] // list is a reference type
l2 = l      // l2 is now a reference to the same list as l
l[0] = 11   // change first element of the one list
print(l2)   // [11,2,3]
```

It is possible to assign multiple variables at once with a *binding assignment*.  This is convenient for returning multiple values from a function.

```php
func f(): // return an int, a string and a dict
  return [1, 'a', {'a':'A'}]

[i, s, d] = f()
print(i)  // 1
print(s)  // 'a'
print(d)  // {'a':'A'}
```

Advanced: The _copy into_ operation (`←` or `<-`) makes a shallow copy of the RHS and copies it into the LHS (- hence, the LHS must be compatible - e.g. the same type)

```php
l = [1,2,3]
l2 = []
l2 <- l   // copy elements from l into l2
print(l2) // [1,2,3]
l[0] = 11 // change l
print(l2) // [1,2,3]  (still same, list l content was changed, not l2's)
```

Copy-into always updates the LHS *in place*; it never rebinds the name. So:

- the LHS must be something that can change: a list, dict, vector, matrix, tensor, orient or signal.
  Copying into an int, real, bool, nil, string (strings are immutable) or enum is an error.
- a future on the RHS (an actor call) is awaited first.
- `d.x <- v` and `l[i] <- v` mutate the value held in the entry and write nothing back, so they
  work through a `const` container. The exception is a property with a getter and a setter: its
  getter returns a temporary, so the mutated result is handed to the setter.
- on a **signal**, a value on the RHS *sets* it, exactly like `.set()`, and a signal on the RHS
  *wires* it (see the dataflow chapter). Both are refused on a signal that is not an undriven
  source (an input, or one already driven by a wire), and from inside a dataflow node body.

```php
var s = signal(10, 0)
s <- 5          // s.set(5)
s <- other      // s now follows the signal `other`
```

### Parameters & Calls

Function parameters can optionally have their type explicitly supplied.  Similarly for the return type. They can also have default values (like C++).  Calls can mix positional and named arguments (positional first)

```php
func f(a :int, b :real = 3) -> string:
  return "a is {a} and b is {b}"

print( f(1,2) ) // "a is 1 and b is 2"
print( f(1) )   // "a is 1 and b is 3"
print( f(b=7, a=2) ) // // "a is 2 and b is 7"
```

Parameters are immutable bindings — they cannot be reassigned within the function body. To work with a mutable copy, shadow the parameter with a new local (e.g., `var x = clamp(x, range(0..100))`).

### Variadic Parameters

Functions can accept a variable number of arguments using the `...` prefix on the last parameter. The variadic arguments are collected into a list:

```php
func sum(...nums):
    var total = 0
    for n in nums:
        total = total + n
    return total

print( sum(1, 2, 3) )  // 6
print( sum() )         // 0 (empty list)
```

Variadic parameters can be combined with regular and default parameters. When a function has a variadic parameter, named arguments can appear before the positional variadic arguments:

```php
func format(sep = ", ", ...items):
    var result = ""
    var first = true
    for item in items:
        if not first:
            result = result + sep
        result = result + string(item)
        first = false
    return result

print( format("x", "y", "z") )           // "x, y, z" (sep uses default)
print( format(sep=" | ", "a", "b", "c") ) // "a | b | c"
```


## Operators

The operators `+`, `-`, `*`, `/` work how you'd expect on builtin numeric types.  The remainder operator is the `rem` keyword (sign of the dividend — e.g. `-7 rem 3` is `-1`).  Vectors and Matrices also support `+`, `-` and `*`, performing matrix multiplication, vector*matrix multiplication and dot products (two vectors).

Note: `%` is *not* a binary operator in Roxal — it is reserved for the percent literal suffix (e.g. `50%`).  Use `rem` for the remainder operation.

```php
m = [1 2
     3 4]
v = [1 2]
print(m*v) // [5 11]
```

In addition, + can also be used for:
  * string concatenation (when the left-hand-side is a string) - "hello "+"world".  This also directly converts most types into strings: "hello "+5 → "hello 5"
  * list concatenation: [1,2,3]+[4,5,6] → [1,2,3,4,5,6].  Both sides must be lists (like vector and dict operators); `list + non-list` is an error.  To add a single element, use `list.append(x)` (or `list + [x]` for a non-mutating concatenation).

Boolean operators `and`, `or` and `not` work on the bool type.  `(true and true and not false)` → `true`

Bitwise operators `|` (or), `&` (and), `~` (not) and `^` (xor) work with bool, byte and int types.
In addition, `|` for dict will merge two dicts into one (with precedence for the RHS keys) and `&` for dict will yield a dict with the intersection (common) keys (with values from the LHS in case of a common key in both)

```php
print({'a':1,'b':2} | {'b':3,'c':4}) // {"a": 1, "b": 3, "c": 4} - keys from LHS or RHS
print({'a':1,'b':2} & {'b':3,'c':4}) /  {"b": 2} - keys in LHS and RHS
```

The equality operators `≟` (is equal to), `≠` (not equal to), `<` / `>` (less / greater than), `≤` / `≥` (less / greater than or equal to) function as expected bool, byte, int, decimal, range, vector & matrix.  Note that the `==` and `!=` or `<>` familiar from C are also available.

```php
if 5 ≥ 4:
  print('always')
v = [1 2]         // vector
print(v == [1 2]) // true
```

However, for most reference types, like user-defined objects & actors (more below), equality only compares the reference.

The `is` operator:
  * Checks identity - when the operands are two (non-type) values, it compares them for being the same object (e.g. list & dict)
  * Checks type - when the LHS is a type

```php
l = [1,2,3]
l2 = [1,2,3]
print(l is l2)   // false, same content, different lists
print(l is list) // true, it is a list
l3 = l2
print(l3 is l2)  // true, the two variables l3 & l2 reference the same list
print(1 is 1)    // true, same as == for value types
```

The `in` operator checks for membership/containment:
  * For lists: checks if an element is in the list
  * For dicts: checks if a key exists in the dict
  * For strings: checks if a substring is present
  * For ranges: checks if a value is within the range (respecting step)

```php
print(2 in [1, 2, 3])           // true
print('key' in {'key': 'val'})  // true
print('ell' in 'hello')         // true (substring)
print(5 in range(1..10))        // true
print(5 in range(0..10 by 2))   // false (5 not on step boundary)
print(4 not in [1, 2, 3])       // true (not in)
```


## Indexing

Indexing uses the [] notation.  It works as expected for lists, dicts (by key), strings, vectors and matrices.
In addition, there is a builtin `range` type, that can be used for slicing lists.

There are two notations for ranges:
  * using `..` - range(_start_.._end_), range(_start_..<_one_past_end_) and also with an optional stride range(_start_.._end_ by _stride_)
    * without the `<` the _end_ is inclusive, with `<` it is excluded
  * or using `:` - range(_start_:_end_) - exclusive, or with a stride range(_start_:_end_:_stride_).

In each case, the _start_ or _end_ can be omitted to indicate 'from 0' or 'to the end'.  Negative values count from the end of the value being indexed rather from the beginning.  A negative stride jumps backward.  Omitting both - range(\:) is synonymous with 'everything'.

To see what is included in a range, you can construct a list from it (when definite):

```php
print(list( range(1..5) ))   // [1, 2, 3, 4, 5]
print(list( range(1..<5) )) // [1, 2, 3, 4]
l = [1,2,3]
print( l[range(::-1)] ) // [3, 2, 1]  (indexing everything, in reverse)
print( len( range(0..<10) )) // use len() to count elements: 10
for i in range(1..10 by 2):
  print(i) // 1 3 5 ...
```

Indexing with ranges:
```php
l = list(range(0..<10)) // make a list [0,1,2,...,9]
print( l[0] )         // 0
print( l[1..2] )      // [1,2] - notice don't need range() here
print( l[1..8 by 2] ) // [1,3,5,7]
print( l[5::-1] )     // [5, 4, 3, 2, 1, 0]
s = 'Hello world'
print( s[::-1] )      // "dlrow olleH" ('by -1' reverses)
print( s[:-1] )       // "Hello worl" (all but last)
m = [1 2 3            // 2x3 matrix
     4 5 6]
print( m[0..1,0..1] ) // [1 2; 4 5] submatrix
```

## Vectors, Matrices & Tensors

Roxal provides three types for numerical arrays: `vector` (1D), `matrix` (2D), and `tensor` (arbitrary dimensions).

### Vector and Matrix Literals

```php
var v = [1.0 2.0 3.0]      // 3-element vector (space-separated)
var m = [1 2 3; 4 5 6]     // 2x3 matrix (semicolon separates rows)
var m2 = [1 2              // can also use newlines between rows
          3 4]
```

Quantity literals are accepted as elements and converted to their SI scalar at construction time.

```php
var pose = [10mm 20mm 30mm 0deg 45deg 90deg]   // mixed dims OK
var rates = [1m/s 0.5rad/s]                    // also OK
// var bad = [10mm 20]                          // error: bare non-zero with quantity
```

### Tensor Creation

Tensors are created using the `tensor()` constructor:

```php
var t1 = tensor(10)                           // 1D tensor with 10 elements (zeros)
var t2 = tensor(2, 3, 4)                      // 3D tensor with shape [2, 3, 4]
var t3 = tensor(3, data=[1.0, 2.0, 3.0])      // 1D tensor with initial data
var t4 = tensor(2, 3, dtype='float32')        // specify data type
```

Supported `dtype` values: `'float16'`, `'float32'`, `'float64'` (default), `'int8'`, `'int16'`, `'int32'`, `'int64'`, `'uint8'`, `'bool'`

#### Raw bytes ↔ tensor

`data=` takes a list of *values* (converted per element). To instead reinterpret a raw byte blob as a tensor — for example, decoding a binary buffer read from a file or socket — use `bytes=` with an explicit `shape` and `dtype`:

```php
var blob = fileio.read_file('frame.raw', 'binary')       // packed byte list
var img  = tensor(shape=[480, 640, 3], dtype='uint8', bytes=blob)
```

The byte list length must equal `numel(shape) * dtype_size` (host byte order). `data=` and `bytes=` are mutually exclusive. Wrap the source in `move()` (`tensor(..., bytes=move(blob))`) to transfer ownership — the source list becomes `nil` and the transfer avoids a copy where possible.

`t.to_bytes()` is the inverse: it copies the tensor's raw element buffer into a packed byte list, which round-trips back through `bytes=`:

```php
var raw = img.to_bytes()                                  // packed byte list
fileio.write(h, raw)                                      // write it out
var same = tensor(shape=[480, 640, 3], dtype='uint8', bytes=raw)
```

These conversions behave identically whether or not the ONNX Runtime backend is compiled in.

### Tensor Indexing and Properties

```php
var t = tensor(2, 3, data=[1,2,3,4,5,6])
print(t[0, 1])       // element at row 0, col 1
t[1, 2] = 99         // assign element
print(t.shape())     // [2, 3]
print(t.dims())      // 2 (the number of dimensions)
print(len(t))        // 6 (total elements)
print(t.dtype())     // 'float64'
```

### Value Semantics

Unlike `list` and `dict`, the mathematical types `vector`, `matrix`, and `tensor` have *value semantics*. Assignment creates an independent copy, matching mathematical intuition:

```php
var v = [1.0 2.0 3.0]
var v2 = v           // v2 is an independent copy
v2[0] = 99
print(v[0])          // 1 (original unchanged)
print(v2[0])         // 99

var t = tensor(3, data=[1.0, 2.0, 3.0])
var t2 = t           // t2 is an independent copy
t2[0] = 99
print(t[0])          // 1 (original unchanged)
```

### Type Methods

Vectors, matrices, and tensors have built-in methods:

```php
var v = [3.0 1.0 4.0 1.0 5.0]
print(v.sum())        // 14
print(v.min())        // 1
print(v.max())        // 5
print(v.norm())       // Euclidean norm
print(v.normalized()) // unit vector
print(v.dot([1.0 0.0 0.0 0.0 0.0]))  // 3

var m = [1 2; 3 4]
print(m.sum())        // 10
print(m.min())        // 1
print(m.max())        // 4
print(m.rows())       // 2
print(m.cols())       // 2
print(m.transpose())  // [1 3; 2 4]
print(m.determinant()) // -2
print(m.trace())      // 5
print(m.norm())       // Frobenius norm

var t = tensor(2, 3, data=[3.0, 1.0, 4.0, 1.0, 5.0, 9.0])
print(t.sum())        // 23
print(t.min())        // 1
print(t.max())        // 9
print(t.shape())      // [2, 3]
print(t.dims())       // 2 (the number of dimensions)
print(t.dtype())      // 'float64'
print(t.to_bytes())   // raw element buffer as a packed byte list
print(t.reshape(3, 2).shape())     // [3, 2] -- the same elements, row-major
print(t.reshape(1, 2, 3).shape())  // [1, 2, 3] -- adding a model's batch axis
print(t.reshape([6]).shape())      // [6] -- the dimensions may come as a list
```

`reshape` keeps the elements in row-major order and refuses a shape whose
element count differs. It returns an independent tensor, like any other
value-semantics operation.

### Arithmetic Operations

Element-wise arithmetic works with +, -, *, / for same-shaped tensors. Vectors and matrices also support matrix multiplication:

```php
var v1 = [1.0 2.0 3.0]
var v2 = [4.0 5.0 6.0]
print(v1 + v2)       // [5 7 9]
print(v1 * v2)       // dot product: 32

var t1 = tensor(3, data=[1.0, 2.0, 3.0])
var t2 = tensor(3, data=[1.0, 1.0, 1.0])
print(t1 + t2)       // element-wise addition
```

## Orient

The `orient` type represents a 3D orientation (backed by a unit quaternion). It has value semantics (like vector and matrix).

### Construction

All construction uses named parameters. Exactly one parameter group may be specified (or none for identity):

```php
var o = orient()                                   // identity (no rotation)
var o = orient(r=0deg, p=45deg, y=90deg)           // roll, pitch, yaw
var o = orient(rpy=[0deg 45deg 90deg])             // RPY as vector or list
var o = orient(axis=[0 0 1], angle=90deg)          // axis + angle
var o = orient(quat=[0 0 0.707 0.707])             // quaternion [x y z w]
var o = orient(mat=m)                              // 3x3 rotation matrix
var o = orient(euler=[30deg 45deg 60deg], axes="ZXZ")  // Euler angles
```

Angle arguments require `sys.quantity` with angle dimension (e.g., `45deg` or `0.785rad`). Bare zeros are accepted.

RPY convention: Roll about X, Pitch about Y, Yaw about Z (intrinsic XYZ / extrinsic ZYX, aerospace convention).

### Properties (read-only)

```php
var o = orient(r=0deg, p=0deg, y=90deg)
o.r              // -> 0°  (roll as quantity)
o.p              // -> 0°  (pitch as quantity)
o.y              // -> 90° (yaw as quantity)
o.rpy            // -> [0°, 0°, 90°] (list of 3 quantities)
o.quat           // -> [0 0 0.707107 0.707107] (vector [x y z w])
o.mat            // -> 3x3 rotation matrix
o.axis           // -> [0 0 1] (unit rotation axis vector)
o.angle          // -> 90° (rotation angle as quantity)
o.inverse        // -> orient (inverse rotation)
```

### Operators

```php
var o2 = o1 * o2          // composition (Hamilton product)
var v = o * [1 0 0]       // rotate a 3D vector
print(o1 == o2)           // equality (handles q/-q equivalence)
```

### Methods

```php
o.rotate([1 0 0])         // rotate a vector (same as o * v)
o1.slerp(o2, 0.5)         // spherical linear interpolation at t=0.5
o1.angle_to(o2)           // angular distance as quantity
o.euler("ZXZ")            // Euler angles for given axis convention
```

## Control Statements

Common control statements, `if`, `for`, `while`.  For can iterate over ranges, lists and dicts.

```php
if true:
  for i in range(..<10):
    print(i)

for e in [-1,-2,-3,-4]:
  print(e)

i = 10
while i > 10:
  print(i)
  i = i - 1

for [k :int,l] in [[1,2],[3,4]]:
  print("k={k} l={l}") // k=1 l=2 ; k=3 l=4

for k in d: // keys of dict d
  print(k)

for [k,v] in d:  // keys and values of dict d
  print("k={k} v={v})
```

Inside a loop body, `break` exits the loop and `continue` skips to the next iteration. Both compose with the `if` modifier:

```php
for i in range(..<10):
  break if i == 5     // stop the loop
  print(i)            // prints 0..4

for n in nums:
  continue if n < 0     // skip negatives
  process(n)
```

`break` and `continue` always target the innermost enclosing loop. They are not valid outside a loop.

### Jump and Label

Occasionally a structured loop is awkward. `label <name>` marks a position and `jump <name>` transfers control to it. Like `break`/`continue`, `jump` composes with the `if` modifier; it may target a label in the same or an enclosing scope (jumping outward, or back to retry).

A common use is jumping *back* to retry:

```php
var attempts = 0

label retry // "retry" is label name, which is an identifier you choose
attempts = attempts + 1

jump retry if not connect() and attempts < 3   // retry until connected, up to 3 tries
```

Usually, it is a good idea to avoid using `jump` in favour of structured control via statements like `while`, `for`, `match`, `break` and `continue` which may give more readable code.


### Match Statement

The `match` statement provides pattern matching similar to Python's match or C's switch. It works with any type and supports multiple patterns per case, range matching for numeric types, and a default case.

```php
// Simple value matching
func get_name(n :int) -> str:
  match n:
    case 1:
      return "one"
    case 2:
      return "two"
    case 3:
      return "three"
    default:
      return "other"

print(get_name(2))  // "two"
print(get_name(5))  // "other"

// Multiple patterns per case
func classify(n :int) -> str:
  match n:
    case 1, 2, 3:
      return "small"
    case 10, 20, 30:
      return "large"
    default:
      return "medium"

print(classify(2))   // "small"
print(classify(15))  // "medium"

// Range matching with naked ranges (like indexing)
func age_group(age :int) -> str:
  match age:
    case 0..12:        // closed range (0 to 12 inclusive)
      return "child"
    case 13..19:       // 13 to 19 inclusive
      return "teen"
    case 20..64:       // 20 to 64 inclusive
      return "adult"
    case 65..:         // 65 and above (open-ended)
      return "senior"
    default:
      return "unknown"

print(age_group(5))   // "child"
print(age_group(15))  // "teen"
print(age_group(70))  // "senior"

// String matching
func handle_command(cmd :str) -> str:
  match cmd:
    case "start", "begin":
      return "starting"
    case "stop", "end":
      return "stopping"
    default:
      return "unknown command"

print(handle_command("start"))  // "starting"
print(handle_command("end"))    // "stopping"
```

Match cases are evaluated in order. The first matching case executes and then control exits the match statement. Ranges in case patterns use the same syntax as indexing: `..` for closed ranges, `..<` for half-open ranges, `:` for Python-style slicing. Start or end can be omitted for open-ended ranges.


### With Statement

The `with` statement brings enum labels or object/actor members into scope, allowing you to reference them without prefixing.

```php
// With enum types - brings enum labels into scope
type Color enum:
  Red
  Green
  Blue

with Color:
  var c1 = Red      // instead of Color.Red
  var c2 = Green    // instead of Color.Green
  var c3 = Blue     // instead of Color.Blue
  print(c1)

// Combining with and match for cleaner code
with Color:
  var picked = Green
  match picked:
    case Red:
      print("Red picked")
    case Green:
      print("Green picked")
    case Blue:
      print("Blue picked")

// With object/actor instances - brings members into scope
type Point object:
  var x :int
  var y :int

var p = Point(x=10, y=20)
with p:
  print(x)  // instead of p.x
  print(y)  // instead of p.y
  x = 15    // instead of p.x = 15
```

**Important notes:**
- For **enums**, use the type name: `with EnumType:`
- For **objects/actors**, use an instance: `with instance:`
- The with statement creates a new scope
- Names from the with context are resolved before module-level names
- Currently requires compile-time known types (Phase 1 implementation)


## Modules

Similar to Python, a roxal file (`.rox`) is a module.  The variables declared at the 'top level' of the file are considered 'module scoped' variables.
You can import one module into another via the `import` statement.

`mymain.rox`:
```php
import mymodule

mymodule.showVersion() // prints Version 1.0
```

`mymodule.rox`: (same folder)
```php
func showVersion():
  print('Version 1.0')
```

Notice that accessing the symbol names from the imported module required prefixing them with the module name separated by period(s).
If you want to import all of the module's names into the current module scope, you can use `import mymodule.*'

```php
import math.*
print(cos(0.0)) // didn't need to write math.cos
```

You can nest modules using folders in the filesystem: e.g. to import `mymodule/submodule/toplevel.rox`

```php
import mymodule.submodule.toplevel
```

(the folder containing the `mymodule/` folder must be the module paths - see below)

If you need to have several .rox files in your module, you can place them in a folder containing a specially named `init.rox` file, and the import will execute that file as the module's file (the module name will be the folder name).  This file could, for example, import other files from that folder to help implement the module.

As in Python, importing something *inside* such a folder module runs the folder's `init.rox` first: `import mymodule.submodule` imports `mymodule` (running `mymodule/init.rox`, if there is one) and then `submodule`.  A folder without an `init.rox` is just a namespace.

A module's top-level code runs **once**, the first time an `import` of it executes, however many modules import it; later imports just bind the name.  Two modules may import each other: the second import finds the first module partly initialized (only what ran before its `import` statement exists yet), again as in Python, so put such cross-references inside functions rather than at the top level.

Compiled modules are cached in `.roc` files beside their source.  Editing a module — including one that other modules import — is picked up automatically on the next run; nothing needs recompiling by hand (`--recompile` and `--nocache` remain available).

### Module search paths

Roxal resolves `import` statements by searching a list of module paths. The
paths can be supplied explicitly via the `ROXALPATH` environment variable or the
`-p` command line option. Multiple paths may be provided by repeating the option or using the platform-specific
separator (`:` on POSIX, `;` on Windows) in `ROXALPATH`.

When executing a script file, the directory containing that script is always
added implicitly as the first search path.


## Objects

While understanding Object-Oriented-Programming (OOP) may not be necessary for robotics application programmers, Roxal has a familiar set of OOP features.

An object type (aka class) can be declared and instantiated thus:

```php
type MyObjType object:

  var a :int  // member variable (sometimes called a property)
  private var b :int = 3

  proc init():  // init is the constructor (can have params)
    print('constructed')

  func double_a_by_b():
    return 2*a*b  // no need to use this.a (unlike self. in Python)


// instantiate an instance:

myobj = MyObjType()
myobj.a = 2    // a is public (b it not)
print( myobj.double_a_by_b() ) // method call - prints 12
```

Inheritance uses the `extends` keyword:

```php
type ChildObjType object extends MyObjType:

  var c :real

child = ChildObjType()
child.a = 2
child.c = 1.5
d = child.double_a_by_b()
print(child is MyObjType)        // true
print(ChildObjType is MyObjType) // true
```


### Property Accessors

Member variables can have custom getter and/or setter methods by using the accessor syntax with `var` or `const`:

```php
type Widget object:

  // Property with both getter and setter
  var width :int = 100:
    get:
      print("Getting width")
      return _width
    set:
      print("Setting width to {value}")
      _width = value

  // Read-only property (const with getter only)
  const height :int = 50:
    get:
      return _height

  // Write-only property (setter only)
  var depth :int = 25:
    set:
      _depth = value

  // Computed property
  var area :int :
    get:
      return _width * _height

  proc init():
    _

var w = Widget()
w.width = 200      // Calls the setter
print(w.width)     // Calls the getter
print(w.height)    // Calls the getter (read-only)
w.depth = 30       // Calls the setter (write-only)
```

**Key points:**
- A private member var `_<name>` is automatically created
- The `value` parameter is available in setters
- For `const` properties, the backing field is also marked as const (and the getter should only return a constant expression)


### Interfaces

An object or actor type can declare conformance to one or more interfaces with `implements`:

```php
type Showable interface:
  func show()
  var label :string         // abstract: requires get + set on implementer

type Widget object implements Showable:
  var label :string         // a plain `var` satisfies the abstract get/set
  func show():
    print(this.label)

w = Widget("hi")
w.show()
print(w is Showable)        // true
print(Widget is Showable)   // true
```

**What an interface can declare**

| Form | Meaning |
|---|---|
| `func foo()` | abstract method — implementer must provide a body |
| `var X :T` | abstract get + set requirement (sugar for the verbose form below) |
| `var X :T:` followed by abstract `get` and/or `set` | abstract read-only / write-only / read-write |
| `const X :T = literal` | concrete static const — inherited by implementers as `Impl.X` |
| `type Inner ...` | nested type — inherited by implementers as `Impl.Inner` |


**Conformance**

For each abstract requirement, the implementer must supply a satisfying declaration:

| Interface declares | Plain `var X` | Plain `const X = lit` | Explicit `get` only | Explicit `set` only | Explicit `get` + `set` |
|---|---|---|---|---|---|
| Abstract `get` only (`var X :T:` `get`) | ✅ | ✅ | ✅ | ❌ | ✅ |
| Abstract `set` only (`var X :T:` `set`) | ✅ | ❌ | ❌ | ✅ | ✅ |
| Abstract `get` + `set` (`var X :T`) | ✅ | ❌ | ❌ | ❌ | ✅ |


**Inheritance**

Concrete interface members (consts and nested types) are inherited by implementers, so `Impl.X`, `Impl.Inner`, and instance access (`inst.X`, `inst.Inner`) all work. The implementer's own declaration takes precedence over an inherited one with the same name; among multiple `implements` clauses, the first listed wins.

An interface may `extends` another interface (single inheritance, interface→interface only). An object/actor type may `extends` one parent type and `implements` any number of interfaces — `is` walks both relationships, so `inst is I` is true whether `I` is reached via `extends` or `implements`. Interfaces themselves cannot be instantiated.


### Overloading

A name function or method can be declared multiple times in the same scope when the parameter signatures distinguish each declaration. The compiler picks the best match at the call site:

```php
func handle(x :int):
  print("int " + x)

func handle(x :string):
  print("str " + x)

handle(5)        // → "int 5"
handle("hello")  // → "str hello"
```

The same applies to methods on object/actor types and to `init` constructors:

```php
type Box object:
  var v :int = 0
  var s :string = ""

  proc init(x :int):
    this.v = x

  proc init(x :string):
    this.s = x

  func handle(x :int): print("int " + x)
  func handle(x :string): print("str " + x)

var a = Box(5)       // picks init(int)
var b = Box("hi")    // picks init(string)
b.handle(42)         // → "int 42"
```


### `proc init(*)` — auto-init from public properties

When a type's `init` should just take a value for each of its public properties (the same shape the no-init auto-construct already provides), write `proc init(*)`. The single `*` parameter is sugar for one synthesized named parameter per public, writable property, in the **order they appear in the type body**. Each synthesized parameter takes the corresponding property's declared type. At entry, the params are auto-assigned to the corresponding members; the body then runs as a post-action.

**Every synthesized param has a default**, so calls can omit any/all args. The default is either:

* The property's explicit initializer expression (`var x :int = 5` → default `5`), or
* When no initializer is present, the same implicit default the type-construction layer would use for an uninitialized property — `0` / `0.0` / `false` / `""` / etc. for builtin value types, **`nil`** for user-defined object/actor types and for fully untyped fields (`var x` with no type).

The synthesized param set follows the type's public, settable surface:

* Plain `var` (no accessor block) — included.
* Accessor `var X :T: get: … set: …` (with at least a `set:`) — included; `init(*)` writes the value **directly to the synthetic `_<name>` backing field**, bypassing the user setter. Setters often assume the object is already fully constructed, so running them mid-prologue is a footgun. If you want setter validation during init, write the init out explicitly.
* Accessor `var X :T: get: …` (no `set:`) — **excluded**. A get-only accessor declares "computed / read-only on the public surface"; surfacing it as an init(*) named arg would let callers write through what was meant to be immutable. Calling `Type(<getOnlyField>=…)` therefore errors as an unknown parameter. To set the backing field at construction, write the init out explicitly.
* `const` properties are **excluded**.

```php
type Point object:
  var x :int = 0
  var y :int = 0

  proc init(*):                // ≡ proc init(x :int = 0, y :int = 0): this.x=x; this.y=y
    if x < 0: this.x = 0       // body adjusts AFTER auto-assignment

var a = Point(3, 4)            // x=3, y=4
var b = Point(y=5)             // x=0 (default), y=5
var c = Point(1, y=2)          // x=1, y=2 (mixed positional/named)
var d = Point()                // x=0, y=0 (both default)
```

`proc init(*)` is a regular overload candidate — it coexists with other `init` signatures and overload resolution picks the best match per call site:

```php
type Point object:
  var x :int = 0
  var y :int = 0

  proc init(*):                // member-by-member
  proc init(s :string):        // parse "x,y"
    var parts = s.split(",")
    this.x = int(parts[0]); this.y = int(parts[1])

Point(1, 2)        // → init(*)
Point("3,4")       // → init(string)
```

Dict-form construction (`Point({x:1, y:2})`) is routed by ordinary overload resolution — declare an explicit `init(d :dict)` if you want that call form alongside `init(*)`.

**Note:**

* Only the type's *own* public properties become synthesized params. Inherited public properties keep their declared defaults; they are not reachable via `init(*)` named args (this may relax in a later version).

**Resolution rules** (best to worst):

1. **Exact** type match
2. **Subtype** match (object/actor `extends` or `implements` chain)
3. **Strict-implicit conversion** — safe widening (`byte → int`, `int → real`, etc.) — works in any context
4. **Untyped wildcard** — a parameter with no declared type matches anything
5. **Non-strict-only implicit conversion** — lossy or surprising conversions like `string → int`, only allowed when the call site is non-strict (e.g., module-scope code) — ranked below untyped so a wildcard catches the conversion before it silently fires
6. **User-defined implicit conversion** — `implicit operator T()` on the source or `implicit init(S)` on the target
7. **Variadic absorption** — args consumed by a `...args` variadic param

A candidate's score is the sum of its per-arg ranks. The lowest-summed candidate wins. Ties are broken by "fewer params filled by their default value." If a tie still remains, the call is **ambiguous** and reported as an error — at compile time when all argument types are known statically, otherwise at runtime, with the conflicting overloads listed.

**First-class references** preserve overloading. Assigning `g = foo` (where `foo` is overloaded) binds `g` to the whole overload set; calling `g(...)` still dispatches to the right overload. Same for `g = obj.method`:

```php
g = handle
g(5)        // → "int 5"
g("world")  // → "str world"
```

**Interfaces** can declare multiple abstract overloads of a name. An implementer must satisfy each abstract overload signature with a matching concrete one (same parameter types, return type same or a subtype):

```php
type Handler interface:
  func handle(x :int)
  func handle(x :string)

type Box object implements Handler:
  func handle(x :int):    print("int")
  func handle(x :string): print("str")
```

**Limitations.** Overloading does **not** apply to operator methods (`operator+`, etc.) — a type still has at most one `operator+`. Statement-action methods are also single-overload per name.



### Operator Overloading

Object types can define custom behavior for operators by declaring specially named methods.  The naming convention uses the `operator` prefix followed by the operator symbol:

```php
import math.*  // math.complex is a pure-Roxal type using operator overloading

var a = complex(3.0, 4.0)
var b = complex(1.0, -2.0)
var c = a + b          // calls a.operator+(b)
print(c.re)            // 4
print(c.im)            // 2
print( (a * 2.0).re )  // 6  (commutative: complex * real)
print( (2.0 * a).re )  // 6  (commutative: real * complex)
print( (-a).re )        // -3  (unary negation)
print( a == complex(3.0, 4.0) ) // true
```

To define operators on your own types:

```php
type Score object:
  var v :int = 0
  proc init(v :int):
    this.v = v

  func operator+(other :Score) -> Score:
    return Score(v + other.v)

  func operator<(other :Score) -> bool:
    return v < other.v

  func operator-() -> Score:  // unary negation (0 params)
    return Score(-v)
```

Supported operators: `+`, `-`, `*`, `/`, `%`, `==`, `!=`, `<`, `>`, `<=`, `>=`, and unary `-`.  Unicode equivalents (e.g., `≤`, `≥`, `≟`, `≠`, `×`) also work.

**Commutative vs asymmetric dispatch:**

When `operator*` is defined alone, it is used for both `obj * x` and `x * obj` (arguments are swapped as needed).  For operators where the left and right sides should behave differently, use `loperator` and `roperator` (which must be defined as a pair):

```php
type Wrapper object:
  var v :real = 0.0
  proc init(v :real):
    this.v = v

  func loperator/(other :real) -> Wrapper:   // Wrapper / real
    return Wrapper(v / other)

  func roperator/(other :real) -> Wrapper:   // real / Wrapper
    return Wrapper(other / v)

var w = Wrapper(10.0)
print( (w / 2.0).v )   // 5  (loperator/)
print( (20.0 / w).v )  // 2  (roperator/)
```

**Rules:**
- Binary operators take exactly 1 parameter; unary `-` takes 0
- A type must define either `operator<sym>` **or** `loperator<sym>`/`roperator<sym>`, not both
- Comparison operators (`==`, `!=`, `<`, `>`, `<=`, `>=`) do not support l/r variants


### Statement Action

A method on an object or actor type can be marked `statement action` to make it run automatically whenever an instance of the type appears as a discarded expression-statement. This lets a type combine cheap, side-effect-free *construction* with a separate *execution* phase that the language triggers at the right moment — useful for builders that should "do their thing" once they're written as a statement.

```php
type Motion object:
  var dist :real = 0.0
  proc init(dist):
    this.dist = dist

  // Composition: build composite Motion via operator+
  func operator+(other :Motion) -> Motion:
    return Motion(dist + other.dist)   // illustrative

  // The 'statement action' modifier
  //  The method takes no parameters.
  statement action func execute() -> Motion:
    print("executing motion of " + string(dist))
    return nil    // nil terminates statement-action chaining

// As a statement: execute() runs automatically.
Motion(10.0)

// As an expression: just constructs; nothing runs.
var m = Motion(20.0) + Motion(5.0)

// Explicit invocation still works.
m.execute()
```

**Triggering:** the action only runs when the *whole expression-statement* is the instance — *not* on `var` RHS, function arguments, condition contexts, or operator operands. So `Motion(10) + Motion(5)` as a statement runs `execute()` on the *composite* Motion (the result of `+`), not on the operands.

**Chaining:** if the action method returns another value of an action-bearing type, that returned value also runs (until a non-action value or `nil` is reached).

**`ignore(value)`:** if you have an expression that *would* trigger a statement-action and want to suppress that triggering at the call site, wrap it with the `ignore(...)` builtin. Acceptable arguments are: futures, instances of types with a `statement action` method, and `nil` (the latter accepted silently to be tolerant of `proc` calls). For other types `ignore()` raises a runtime error — wrapping a value that has no auto-trigger behaviour is almost always a bug.

```php
// suppress the auto-execute() on the discarded composite Motion
ignore(Motion(10.0) + Motion(5.0))
```


### Literal Suffixes

Numeric and string literals can have a *suffix* glued directly after them (no whitespace).  A suffix is resolved to a call to a function annotated with `@suffix`:

```php
@suffix("px")
func pixels(v) -> int:
  return int(v)

var width = 100px    // equivalent to pixels(100)
var height = 50.5px  // equivalent to pixels(50.5)
print(width)         // 100
```

Whitespace disambiguates: `10px` is a suffixed literal, while `10 * px` is multiplication by a variable named `px`.

**Suffix character rules (bare form):**
- Must start with a letter
- Can contain letters, digits, `/` (at most one), `·` (middle dot, for unit multiplication), superscripts (`²`, `³`, `⁻¹`), and `^`
- Maximum 8 characters

**Standalone `%`** is also accepted as a one-character suffix directly after a numeric literal (e.g. `50%`, `0.5%`).  It does not combine with other suffix characters — `5kg%` and `5%kg` are not suffixed literals, and no character (digit or otherwise) may immediately follow a percent literal (`10%3` is a parse error).  A `@suffix("...")` registration whose string contains `%` other than the standalone `"%"` is rejected at compile time.  `%` is *not* a binary operator in Roxal — use the `rem` keyword for remainder.

**Braced form** `{}` allows arbitrary length and additional characters (spaces, hyphens, underscores):

```php
@suffix("m/s²")
func accel(v):
  return v

var a = 9.81{m/s²}  // braced: allows special chars
var b = 9.81m/s^2    // bare: also valid (^ instead of ²)
```

**String suffixes** work similarly:

```php
@suffix("i18n")
func translate(s :string) -> string:
  // look up translation...
  return s

print("hello"i18n)
print('world'{i18n})  // braced form also works
```

**Defining suffix functions:**
- Annotate with `@suffix("suffix_string")`
- Function must accept exactly one parameter (the literal value)
- Multiple suffixes can map to the same return type (e.g., `"mm"`, `"cm"`, `"m"` all returning a `quantity`)
- Suffixes are scoped to the module that defines them; the `sys` module's suffixes are globally available

The `sys` module defines suffixes for physical units — see the `quantity` type below.

**Examples:**

```php
var d = 10m + 500mm       // 10.5m  (auto-converts to common unit)
var speed = 100m / 4s     // 25m/s  (derived dimension)
var force = 5kg * 9.81m/s^2  // 49.05N (Force = Mass × Acceleration)
var angle = 90deg         // 90°  (stored as radians internally)
print(d.inches)           // 413.386  (property getter converts from SI)
```

## Actors

Actors are similar to objects, with a key difference - each actor instance has its *own associated execution thread*.  That is the only thread that executes the actor's methods.

This is an ideal way to achieve concurrency, because actors don't share any state with other actors (or the main program thread) - so there is no need to think about reentrancy or locking.

The syntax for declaring an actor is similar to an object, except it cannot have any non-private member variables.  You can think of calling a method on an actor instance as being more like sending it a message to execute that method.

Note that the caller is not blocked when calling an actor method - instead the call returns immediately with a 'future' for the return value (sometimes called a promise).  This behaves just like the actual return value, but won't be useable until the actor method completes and provides the value.  An attempt to use the return value future before it is ready will block the using thread (- though you can pass futures to other functions, store them etc.).  A future value is always implicitly convertible to the value it is promising.

**Future resolution rules:**

A future carries the type of the value it promises (derived from the actor method's return type annotation).  Futures are resolved (awaited) automatically when the concrete value is needed:

* **Typed function parameters:** A future passes through without resolution if its promised type matches the parameter type (including subtypes via inheritance).  If the types don't match, the future is resolved first, then converted.
* **Untyped parameters:** Futures always pass through as-is.
* **Operators** (`+`, `*`, `>`, etc.): Both operands are resolved before the operation.
* **`for..in`:** The iterable is resolved before iteration begins.
* **Conditions** (`if`, `while`): The condition is resolved before evaluation.
* **Property access/assignment:** The receiver (and assigned value) are resolved.
* **Explicit cast:** `real(future_real)` resolves the future (similar to how `real(signal)` samples a signal).
* **Variable assignment with type:** `var x:int = future_real` resolves and converts.

In short: futures flow through untyped and type-matching boundaries, and are resolved at the point of first use that requires a concrete value.

```php
type Worker actor:

  private var amount :real = 1.0

  proc addto(r :real):
    amount = amount + r
    wait(200ms)  // 'sleep' for a bit

  func currentAmount() -> real:
    wait(300ms)
    return amount

w = Worker()
w.addto(2.0) // doesn't block

amt = w.currentAmount()  // also doesn't block (amt is a 'future real')

// constructing a real() from a 'future real' always resolves it to the real value
//  (hence, this will block for ~300ms until the Worker currentAmount() method completes
//    - i.e. until that future promise has been fulfilled)
print( real(amt) ) // 3
```

### Awaiting multiple things: `allof` and `anyof`

`wait(for=fut)` awaits a single future. To await several at once, the `sys` module provides two combinators:

* `allof(...items)` — returns a future that resolves when **all** input items resolve. The resolved value is a list of values in argument order.
* `anyof(...items)` — returns a future that resolves when **the first** input resolves. The resolved value is a dict `{"index": i, "value": v}` where `i` is the position of the winning slot.

Each input may be a future, an event type, or a bool signal expression (e.g. `c > 20`). Different kinds may be mixed in the same call. Each positional argument can be a single awaitable or a list of awaitables (lists are flattened one level).

Because both return a future, the combinators compose — the output of one can be fed into another.

```php
type W actor:
  func compute(n :int) -> int:
    wait(ms=10)
    return n * 10

w1 = W()
w2 = W()

# Wait for ALL — get values in argument order
results = wait(for=allof(w1.compute(1), w1.compute(2), w2.compute(3)))
print(results)             # [10, 20, 30]

# Wait for FIRST — w2 is a separate actor, so it can race ahead
got = wait(for=anyof(w1.compute(1), w2.compute(2)))
print(got.index, got.value)

# Mix kinds: future + event + bool signal — useful for cancellation
type AbortRequested event
c = clock(20)
c.run()
got = wait(for=anyof(w1.compute(99), AbortRequested, c > 50))

# A list arg is flattened one level
results = wait(for=allof([w1.compute(1), w1.compute(2)], w1.compute(3)))

# Combinators nest naturally — both return real futures
nested = wait(for=allof(anyof(w1.compute(7), w1.compute(8)), w2.compute(9)))
```

Edge cases:

* `allof()` with zero awaitables resolves immediately to `[]`.
* `anyof()` with zero awaitables raises (it would deadlock).
* For event/signal slots, the slot's resolved value is the event instance / the signal value at the moment its predicate became true.

## Exceptions

```php
try:
  dostuff()
except e :RuntimeException:
  print("Something exceptional happened: "+e)
finally:
  print("That's all")
```

The built-in exception types form a small hierarchy rooted at `exception`:

| Type | Raised by |
|---|---|
| `exception` | base type — an `except e :exception:` handler catches everything |
| `RuntimeException` | errors detected while running |
| `ZeroDivisionError` | a `/` or `rem` with a zero divisor (subtype of `RuntimeException`) |
| `FileIOException` | fileio errors, e.g. `read_line` on a binary file (subtype of `RuntimeException`) |
| `UnavailableError` | a failure that only means "not now": a service unreachable, or too slow for its deadline (subtype of `RuntimeException`). A dataflow node whose asynchronous body (such as a model's `predict`) fails with one keeps its last outputs instead of ending the run, and tries again |
| `ProgramException` | application-level failures |
| `ConditionalInterrupt` | an `until` condition becoming true |
| `AssertionError` | a failed `assert` (a *direct* subtype of `exception`, so an `except e :RuntimeException:` around the code under test cannot swallow it) |

For example, dividing by zero raises a catchable `ZeroDivisionError`:

```php
for d in [1, 0, 2]:
  try:
    print(10 / d)
  except e :ZeroDivisionError:
    print('cannot divide by zero')
```


### Assertions

`assert` checks that a condition holds and raises an `AssertionError` if it does
not.  It is a statement, not a function, which is what lets the compiler report
*why* it failed:

```php
var actual = 'ping'
assert actual == expected, 'reply should be pong'
```

```
assertion failed: actual == expected
  left:  'ping'
  right: 'pong'
  reply should be pong
```

The failure message names the expression as it was written and, when the
condition is a comparison (`==`, `!=`, `<`, `<=`, `>`, `>=`, `is`, `in`,
`not in`), the value of each side — the thing you actually want to know.  Each
operand is evaluated exactly once, so `assert next() == 3` consumes one item.
The trailing message is optional.

Both spellings are accepted, and unparsing reproduces whichever was written:

```php
assert a < b                 // Python style
assert(a < b, 'too big')     // C style
```

The raised `AssertionError` is an ordinary catchable exception.  `string(e)`
gives the message above, and `e.detail` carries the pieces for programmatic use:
`expression`, `left` and `right` (when the condition was a comparison), and
`message` (when one was supplied).

```php
try:
  assert a == b
except e :AssertionError:
  print(e.detail['left'])
```

Assertions are always compiled in — there is no flag that strips them — so use
them for conditions that must hold, not for input validation you expect to fail.


## Events

Events are useful for constructing responsive programs.  For robotics, this may be to respond to I/O, sensor data or other internal states of the program.

Event *types* are declared similarly to object and actor types.  An event type describes the payload that will be attached to each occurrence of the event:

```php
type ButtonPressed event:
  var buttonId :int

when ButtonPressed occurs as evt:
  print('button '+evt.buttonId+' pressed')

emit ButtonPressed(buttonId=7)   // creates a fresh event instance and delivers it
```

Each `emit` call constructs a new event instance.  Instances are immutable snapshots: the handler receives the occurrence as `evt` above and can read the payload members.  Event types can inherit from other event types to reuse payload fields:

```php
type DeviceEvent event:
  var deviceId :int

type LowBattery event extends DeviceEvent:
  var percentRemaining :real

when LowBattery occurs as evt:
  print('device '+evt.deviceId+' low ('+evt.percentRemaining+'%)')

emit LowBattery(deviceId=42, percentRemaining=12.5)
```

Event types also expose `.when` and `.remove` helpers that mirror the statement form:

```php
var subscription = LowBattery.when(func (evt): print(evt.percentRemaining))
LowBattery.emit(deviceId=1, percentRemaining=9.0)
LowBattery.remove(subscription)
```

### Event Target Filtering

All events have a built-in `target` property that can be used to filter which handlers receive an event.  This is useful for UI frameworks where many widgets may listen for the same event type (e.g., `Clicked`), but each widget only wants to handle events targeted at itself.

Use the `where` clause to filter events by target:

```php
type Clicked event:
  var x :int
  var y :int

var widget1 = "Widget1"
var widget2 = "Widget2"

// Handler only receives events where target == widget1
when Clicked occurs as evt where evt.target == widget1:
  print("Widget1 clicked at " + evt.x + "," + evt.y)

// Handler only receives events where target == widget2
when Clicked occurs as evt where evt.target == widget2:
  print("Widget2 clicked at " + evt.x + "," + evt.y)

// Handler without 'where' receives ALL events (targeted and untargeted)
when Clicked occurs as evt:
  print("Global handler: " + evt.target)

// Emit with a target
emit Clicked(target=widget1, x=10, y=20)  // only widget1 and global handlers fire

// Emit without a target
emit Clicked(x=50, y=60)  // only global handler fires (target is nil)
```

**Notes:**
- The `where` clause currently only supports the pattern `evt.target == <value>`
- The `<value>` is evaluated when the handler is registered
- Handlers without a `where` clause receive all events, including those with no target
- Events emitted without a `target=` argument have `target` set to `nil`

### When handlers run

A handler runs on the thread that declared it -- the main script's, or the actor's -- in between whatever else that thread is doing.  It does not have to wait for the thread to be idle: if the thread is paused in `wait()` or waiting for a future (the result of an actor call, a file read), the handler runs straight away, and the wait carries on afterwards as if nothing had happened.  A handler may itself `wait()`, call actors and read files.

A thread runs one event's handlers at a time.  An event that arrives while a handler is still running (or waiting) is delivered once that handler has finished.

```php
type Tick event

when Tick occurs:
  wait(5ms)                 // fine: only this handler pauses
  print('tick handled')

func work():
  wait(300ms)               // a Tick arriving now is handled during this wait...
  print('work done')        // ...and work() still resumes 300ms after it began
```

An exception that a handler does not catch is an *uncaught* exception: it ends the program (or fails the actor's current call), just like one raised at the top of a script.  It is never delivered to the code the handler happened to interrupt -- that code did not call the handler, so its `try` blocks are not in play.  A handler that should survive a failure needs its own `try`:

```php
when Tick occurs:
  try:
    update_display()
  except e:
    print('display update failed: {e}')
```

(The one deliberate way for an event to interrupt a wait is `wait(...) until <event or signal>`, which the waiting code asks for itself.)

## Signals

Signals in roxal represent values that can (spontaneously) change.  For example, for robotics, they might represent an external input.  Signals can be transformed, using functions (func) into new signals.  To create your own source signals you "call" the builtin `signal` type (e.g. `signal(freq, initial)`), while `clock(freq)` provides a signal that counts up automatically.  A signal's value can be any of the usual roxal value types, but most usefully bool, byte, int, real, vector or matrix.

Conceptually, you can think of signals as like wires in circuit, connected to various 'func' processing nodes that have input (parameter) and output (return) signals.

### Examples

A single clock signal:
```php

c = clock(freq=10)  // an int signal that counts up from 0 at 10Hz (initially stopped)

// register a signal change handler (fires when the value changes)
when c changes as evt:
  print('tick='+evt.value)

c.run()    // start the clock counting
wait(1s)  // keep the script running so we can see ~10 prints
```

Use `changes` to run a handler on any update. Supplying `as evt` binds the automatically-generated event instance that contains the sampled signal value (`evt.value`), a steady-clock duration since the engine started (`evt.timestamp`, a `sys.TimeSpan`), and the signal's own tick count (`evt.tick`). To fire only when a signal hits a specific value, use the `becomes` form:
```php
when c becomes 42:
  print('answer arrived')

when gripperOpen becomes true: // trigger on 'rising edge' only
  print('gripper now open')
```

Transforming a some signals:
```php
initial_v = [1.0 2.0 3.0]  // vector

// source signals need to be explicitly updated with their set() method
s  = signal(freq=10,initial_v)  // source signal at 10Hz with initial vector value
s2 = signal(freq=10,initial_v)  //  (these won't change value unless set() is called)

dp = s*s2    // vector dot product (real scalar signal)

when dp changes as evt: // print if dp changes
  print('dp='+evt.value)

// set the signals in motion
s.run()
s2.run()

// change them
s.set([1.0 3.0 3.0])  // handler above will print dp=16 on next 10Hz boundary
wait(100ms)
s2.set([2.0 1.0 0.5]) // handler above will print dp=6.5 on next 10Hz boundary

wait(500ms)  // don't exit until after next tick & handler runs
print('done')
```

**A clocked source is sampled.** `set()` / `<-` on a signal with a frequency
*stages* the value; the signal's next tick publishes it as the sample at that
boundary. Writes within one period replace each other (the last one wins and
earlier ones are invisible to nodes, samplers and handlers), and `changes` /
`becomes` fire once, at the boundary, only if the published sample differs
from the previous one: with `s` false, `s <- true; s <- false` within a period
publishes one false sample and fires nothing. `.value` reads the latest write
back at once, so a script always sees its own command. An event-driven signal
(frequency 0) publishes every `set()` immediately, as before. A signal the
controller feeds (an input port) is a clocked source the engine ticks; `.set`
and `<-` on it are refused by name.

**Signals and value-semantics types (tensor, vector, matrix).** `set()` stores
a copy-on-write snapshot, exactly like assignment: the setter keeping its
reference and mutating in place never alters what samplers observe, and a
sampler mutating a sampled value never alters the store. Change detection is
by *content* for these types (a re-`set()` with equal contents fires nothing).
Publishing a **const (frozen)** value is zero-copy — immutability makes the
reference safe to share — and the sampled value stays frozen, so mutation
attempts fail loudly. This makes signals the sanctioned channel for streaming
data between actors and the main thread without shared mutable state:

```roxal
# producer (e.g. a camera actor)
var pub: const tensor = move(frame)   # freeze in place (sole owner: no copy)
sig.set(pub)                          # zero-copy publish

# consumer (main thread or another actor)
when sig changes as evt:
    render(evt.value)                 # frozen; content-change-detected
```

See `examples/opencv-signals.rox` for the full camera → dataflow-transform →
UI pipeline built this way. Note that dataflow function nodes execute on the
engine's thread, where module variables are frozen — keep function nodes pure
(inputs to output) and put stateful work in actors.

**What a function may not do while it runs as a node.** The same function can
be called normally anywhere, with no restriction. Run as a node, it may not set
a module variable or a signal, and it may not change the network it is part of:

- no call or operator on a signal (`f(other)`, `other + 1` — each makes a node);
- no `signal(...)` with a frequency, and no delayed signal (`s[-1]`);
- no wiring (`a <- b`), and no `run()` / `stop()`;
- no `when` handler (it would be registered again on every evaluation).

Each is an error that names what was attempted. Build the network outside the
function and pass the signal in as a parameter; inside, a parameter is the
plain value. A node can still make an event-driven signal (`signal(0, v)`) to
return.

**A node that waits holds up the other nodes.** Nodes are evaluated one at a
time, so while one is inside `wait(...)`, or waiting for a result it goes on to
use (an actor call, a file read), no other node runs — clocked ones included,
and a controller's periodic tick with them. That is allowed, and fine for a
short wait, but it is not the way to do slow work. To take time without holding
anything up, **return the future**: a node whose result is a future publishes
its output when the future resolves, and other nodes carry on meanwhile.

```php
type Worker actor:
  func plan(goal :vector) -> list:
    ...                       # slow: runs on the actor's own thread

var w = Worker()

func route(goal :vector) -> list:
  return w.plan(goal)         # good: hands back the future, does not wait

func routeLen(goal :vector) -> int:
  return len(w.plan(goal))    # waits for the plan: every node waits with it
```

An event handler that runs while a node is waiting is ordinary code, not part
of the node: none of the restrictions above apply to it.

**Signals and list/dict payloads.** A `list` or `dict` stored into a signal is
frozen on store, giving the same guarantee by a different mechanism: the
producer may keep mutating its own list, but what samplers see never changes.
A sampled payload is therefore `const` — use `clone()` if you need to modify it.

**Wiring constants.** Non-signal arguments to a lifted function become *wiring
constants*: fixed at wiring time and re-supplied on every tick. They are frozen
too, so a function node cannot mutate one (that would be a data race with the
main thread).

### Nodes with several outputs

For inputs, a function node just takes several parameters. For **outputs**,
declare several return types — `-> [T0, T1, ...]` means "this function yields N
values", as distinct from `-> list`, which means "this function yields one
list". The declaration decides, so the same function means the same thing
whether you call it normally or wire it into the network:

```php
func minmax(v :int) -> [int, int]:
  return [v - 1, v + 1]

[lo, hi] = minmax(3)      // plain call: two values, 2 and 4
[loSig, hiSig] = minmax(c)  // wired: a node with TWO output signals
```

`var [a, b] = ...` is the **declaring** form: it declares each target, so
inside a function they are locals. The bracketed form without `var` assigns to
targets that already exist — and, like any assignment to an undeclared name,
otherwise creates *module* variables, which is both surprising inside a
function and rejected outright inside a dataflow function node. Prefer `var`
when introducing new names:

```php
var [lo, hi] = minmax(3)      // declares lo and hi
[lo, hi] = minmax(7)          // assigns to the existing ones
var [x, y :real] = minmax(3)  // targets may carry their own types
```

The list must have exactly as many elements as there are targets.

A plain call returns the values as a list, so you can also capture the whole
result and pick it apart afterwards — handy when there are too many outputs to
name comfortably:

```php
var res = split(bus)   // a func declared '-> [real, real, real, real]'
a = res[0]
rest = res[1..3]       // an ordinary list slice
```

Note that a function declared `-> list` (or with no declared return type) still
produces a single signal whose value is a list. Both remain useful: see *buses*
below.

### Nodes whose result is a stream

A lifted function whose result is a **signal** -- returned directly, or by a future that resolves to one, as a streaming call does (a gRPC server stream, `predict` on a streaming Triton model) -- does not put the signal on its output: the node **forwards the signal's values** until the signal stops running. The output carries plain values, never a signal of signals: the signal's newest value each time the node runs -- as each arrives on an event-driven network, at each tick on a clocked one (values in between are not seen there, as with any signal sampled at a tick).

```php
func answer(question):
    return llm.predict({'text_input': question})   // a future, resolving to a signal of responses

var reply = answer(questions)      // a node: its output carries each response
```

* **A new input waits for a call in flight.** While the node is forwarding a streaming call, a change of its inputs is held; once the stream ends the node evaluates again, on its latest inputs. (A camera feeding a language model does not cancel every answer it starts.)
* **...or takes over, if you say so.** Set `on_input` on the node's output to `'restart'` and a new input cancels the call in flight and starts the next at once -- for a stream that never ends, or when only the latest input matters:

  ```php
  func follow(target):
      return tracker.Follow(target=target)   // an endless server stream

  var pos = follow(target)
  pos.on_input = 'restart'            // each new target replaces the call ('finish' is the default)
  ```

  It is the node's setting, set through any of its outputs at any time, and works the same on a model's `predict` lifted directly (`reply = llm.predict(prompt)`). Each new input then makes a call, so an input that changes faster than the service answers leaves the output without values. While a call is still starting (before its first response) there is nothing to cancel yet: its stream is dropped as it arrives, and nothing of it shows.
* **A plain signal is just followed.** A function returning a signal that is not a call -- one of the program's own -- stays a function of its inputs: when they change it runs again, and the node follows whatever signal it returns then (so `return a if sel == 0 else b` switches between the two). `on_input` makes no difference to it.
* **A signal that isn't running** -- one the function makes, or another node's output -- is forwarded once, as it is.
* **Several outputs:** a list of N signals feeds the N outputs one each; one signal whose values are lists is split across them, as a returned list is.
* **The node owns a call's stream:** if the node goes away mid-stream, the call is cancelled.
* As for any node, the first value initializes the output: a `when ... changes` handler sees the values after it.

### Behavioural and structural functions

There are two ways to write a function that participates in the network, and
the parameter declarations say which — the same split HDLs make between
describing *what a block computes* and *how blocks are wired together*:

* **Behavioural** — parameters are ordinary value types. Calling it with a
  signal *lifts* it: the function becomes one node whose body runs on every
  tick with the sampled inputs, and the call yields output signals.
* **Structural** — parameters are declared `:signal`. The function receives the
  signals themselves and is **not** lifted: the body runs *once*, as wiring
  code, and whatever it calls internally becomes real nodes.

```php
// behavioural: describes what one node computes
func nand(a :bool, b :bool) -> bool:
  return not (a and b)

// structural: runs once, wires two nand nodes together
func and_gate(a :signal, b :signal) -> signal:
  return nand(nand(a, b), nand(a, b))
```

Either kind may call either kind, to any depth, so a design is not limited to
two levels: a structural function can wire up other structural functions, and a
behavioural function can call any number of ordinary functions inside the one
node it becomes. Module scope is structural too — the top level of a program
that builds a network is wiring code.

Write behavioural functions by default: `func`s calling `func`s over plain
values is the simple case, and one lifted call re-runs that whole computation
each tick. Reach for `:signal` parameters when a composite needs *network-level*
structure inside it — feedback through a delay (`sig[-1]`), sub-nodes at
different rates, or per-node visibility in `inspect`. A single call cannot do
both at once: passing one signal to a `:signal` parameter and another to a
value parameter is an error, since the body would have to be wiring code and
per-tick code simultaneously.

Feedback — and therefore state — is written by declaring a signal first and
binding it afterwards with copy-into, so the expression can refer to the
signal's own previous value. A structural function can do this internally and
hand back the wire, which is how a block comes to own state:

```php
func latch(d :signal, en :signal) -> signal:
  var q = signal(RATE, false)
  q <- hold(d, en, q[-1])     // q[-1] is q one period ago
  return q
```

`q <- expr` makes `q` *follow* `expr`'s signal from then on: `q` carries the
same values in the same tick, and both stay live. Nothing already attached to
either side -- nodes built on `q` or on `expr`, `when` handlers, handles held
elsewhere -- is replaced. One signal can be wired to several targets, and a
wired signal is itself driven, so it can't be set or wired again. A wire that
feeds a node's input from the node's own output without a delay (`q <- f(q)`)
is refused at the statement: put the feedback through `q[-1]`.

Both sides of a `<-` must have the same frequency. See `examples/circuit.rox`
for a worked example: a 74LS-series counter, latch and seven-segment decoder
built from NAND gates, where the feedback loop and two clock rates are the
parts that plain values could not express.

### Buses

Two different things are reasonably called a "bus", and the distinction is
real, so Roxal keeps them separate and never converts implicitly:

* A **bundle** is a plain list *of* signals — what a multi-output node returns.
  It exists only at wiring time; the elements tick independently.
* A **wide wire** is one signal whose value *is* composite — a `vector`,
  `matrix`, `tensor` or `list`. It updates atomically, with a single timestamp.

For a bus of bits, an `int` or `byte` signal with the bitwise operators
(`&`, `|`, `^`, `~`) is usually the cheapest wide wire. To convert between the
two forms, write a behavioural function — one taking N inputs and returning a
single composite, or one declared `-> [T, ...]` to split a composite into N
outputs.

`bundle.sampled()` reads a whole bundle at **one instant**, returning a plain
list of values (non-signal elements pass through unchanged). Prefer it to
sampling each wire separately: two reads can straddle a tick boundary and give
you a combination of values that never existed together.

Note that a cast samples exactly as deep as its target type constrains.
`vector(bundle)` samples, because a vector's elements must be reals so each one
is converted; `list(bundle)` does not, because `list` says nothing about its
elements and there is nothing to convert — it is still the bundle.

### Operators on signals, and when sampling happens

Arithmetic, comparison, bitwise and logical operators all *lift*: if either
operand is a signal, the result is a new signal computed by a node. This
includes `and`, `or` and `not` — with plain values these keep their usual
short-circuit behaviour, but a signal operand cannot be short-circuited on
(its value is not fixed), so it builds a node instead.

This includes `lshift` and `rshift` — Roxal has no `<<` / `>>` tokens, so those
two functions *are* the shift operators and behave like `&`, `|`, `^` and `~`.

A **proc** never lifts. A proc yields no value, so there would be nothing for a
node to carry — it is an action performed now, not a computation the network
can hold. What its parameters receive follows the ordinary rules: a value-typed
parameter (`v :int`) converts, and so samples the signal, which is why
`print(sig)` prints the current value instead of printing on every tick; an
untyped parameter has no conversion and receives the signal itself, as a
`:signal` parameter would.

To get a *value* out of a signal you must sample it explicitly, and there are
exactly two ways:

* an explicit cast: `int(c)`, `bool(flag)`, `vector(pose)`, or `c.value`
* rendering it to text: `"c=" + c` and `"c={c}"` both sample, and so does
  `print(c)` (its parameter is declared `:string`)

Because rendering samples, a formatted string is a **snapshot** — it will not
follow later ticks. If you want a string that *does* track the signal, name the
computation in a function so it becomes a node:

```php
func label(v :int) -> string:
  return "c=" + v

txt = label(c)    // a live string signal
```

Branching on a signal is an error rather than an implicit sample:

```php
if c > 10:        // ERROR: cannot branch on a signal
  ...
if bool(c > 10):  // OK — an explicit sample at this instant
  ...
when c becomes 11:   // usually what you actually wanted
  ...
```

This is deliberate: `c > 10` is a *signal* that changes over time, so silently
freezing one moment of it is almost never what was meant — and in a loop it
would build a new node on every iteration.


## Until

The `until` modifier can be used as a suffix for statements to specify a condition for when the statement execution should be stopped (interrupted).

The until condition can be an event or a boolean valued signal.

```php

type E event

func take_a_while():
  wait(s=10)  // do nothing for 10s

type MyWorker actor:
  proc triggerEventAfterDelay(secs :int):
    wait(s=secs)
    emit E()

worker = MyWorker()
worker.triggerEventAfterDelay(5) // async (immediate return)

// this will execute take_a_while for ~5s until interrupted by E from worker
take_a_while() until E


c = clock(10)  // 10Hz clock signal
c.run()

// this will execute take_a_while for ~2s
//   (20 10Hz ticks until signal 'c > 20' is true)
take_a_while() until c > 20

```


## Adhering `if`

The `if` modifier can be used as a suffix for simple statements - to gate execution on a condition.

```php
var ready = true
move(p1) if ready              // runs because ready is true

var speed = 120
print('high') if speed > 130   // doesn't print

x = compute() if cond          // assignment is gated; if cond is false, x is unchanged
```

`if` and `until` cannot be used together on the same statement.


## Annotations

An *annotation* is a note attached to a piece of code.  It is written on its own line starting with `@` (a name, optionally followed by arguments in parentheses), directly above the thing it describes:

```php
@nonstrict
func parse_width(text :string) -> real:
  var w :real = text    // allowed: non-strict converts "2.5" to 2.5
  return w
```

An annotation is not code that runs.  It tells something that reads your program what to do with the annotated item: the compiler, a library such as `testing`, or a tool such as an editor.  Function bodies are strict by default, so without `@nonstrict` the assignment above is a compile error ("unable to convert string to real in strict mode").  Other annotations you will meet in this guide:

  * `@strict` / `@nonstrict` choose the conversion rules for a function, or for a whole file (see Type conversions above).
  * `@suffix("cm")` makes a function handle literals like `5cm` (see Literal Suffixes).
  * `@test` marks a test function for the `testing` module (see Testing, next).
  * `@ros` on an import, and `@cfunc` / `@cstruct` / `@ctype` for calling C libraries (see the DDS and FFI sections).

An annotation nobody reads has no effect.  So annotations are also a way for tools to keep their own information with your code.  For example, a visual editor can record where each box goes in its diagram:

```php
@df(x=10, y=-5.5)
var a = 1

@act(x=40, y=80)
a = a + 1
```

**Where annotations can go.**  On imports; on declarations (`var`/`const`, `func`/`proc`, `type`); on parameters, properties and methods; and on every statement: assignments, calls, `if`, `while`, `for`, `match`, `scope`, `label`/`jump`, and the rest.  The compiler ignores annotations on statements, so those are only for tools.  Several annotations can be stacked, one per line.

**It must be directly above.**  Put an annotation on the line right before the item it annotates, or right before the next annotation in a stack.  A blank line or a comment line in between is an error, so an annotation can never drift onto the wrong line.  A comment at the end of the annotation's own line is fine.  The one exception is the very top of a file: annotations there followed by a blank line apply to the whole file (e.g. `@strict` on its own at the top makes the file strict).

**Arguments are plain data**: numbers, strings, bools, `nil`, lists and dicts of those, negative numbers, suffixed literals such as `2s`, and bare names.  Other expressions, like `@meta(f())`, are an error.

## Testing (the `testing` module)

`testing` is a unit-test framework written in Roxal.  Tests are ordinary
functions marked with an annotation, and the runner finds them by reflecting
over the module, so nothing has to be registered by hand.  A test asks for the
things it needs by parameter name, and a *fixture* of that name supplies them —
along with the teardown for whatever it set up.

```php
import testing.*

@fixture('module')                 // built once for this module's tests
func channel():
  var ch = connect('localhost:50051')
  cleanup(func(): ch.close())      // runs when the module's tests end
  return ch

@test
func ping(channel):
  assert channel.ping() == 'pong'

@test(timeout=2s)
func echo_roundtrip(channel):
  assert channel.echo('hi').text == 'hi'

run()        // discovers, runs and reports; exits non-zero if anything failed
```

```
my_tests: 2 tests
  PASS      ping (1 ms)
  FAIL      echo_roundtrip (<1 ms)

FAIL echo_roundtrip
  my_tests.rox:17: assertion failed: channel.echo('hi').text == 'hi'
  left:  'hi!'
  right: 'hi'

1 passed, 1 failed (20 ms)
```

Beyond `@test` and `@fixture` there are `@cases` (one run per argument set),
`@skip` and `@xfail`; fixtures come in `'test'`, `'module'` and `'session'`
scopes and may be shared across test modules; a test that overruns its
`timeout=` is interrupted and reported rather than hanging the run; and tests
can be selected by name or tag, from `run()` arguments or command-line flags.

Full documentation — the annotations, fixture scoping and sharing, teardown
semantics, the async helpers and every command-line flag — is in the comment
header of `modules/testing.rox`.


## Advanced: Compute Server

When built with the `server` feature, `roxal --server` starts a TCP compute server for remote actors. A client can then instantiate an actor on that process with `MyActor() at "host[:port]"`.

Useful options:

* `--server` start server mode instead of running a script
* `--port N` listen on port `N` (default `26925`)

The server hosts actor instances and executes remote method calls. `print()` output from those calls is routed back to the originating client by default unless `here=true` is used. The selected output `channel` is preserved across the connection.

For example, on a remote machine (say, 192.168.1.10):
```bash
$ roxal --server
```

With script `remote-example.rox`:
```php

type A actor:
  func sayHi(name: string) -> bool:
    print("Hello {name}")
    return true

var a = A() at '192.168.1.10' // instantiate on the remote server
wait(for=a.sayHi('Client'))   // runs sayHi on the remote
```

Then on a local machine:
```bash
$ roxal remote-example.rox
Hello Client
```

While the `sayHi()` method executed on the remote machine, the output was routed back to the client. (`sys.print()` also accepts a `here=true` parameter to send the output to the actor host's local output sink instead.)

Note that actor instances can be passed to actor methods as args to allow remote actors to make method calls to instances on other remote machines or whereever they were instantiated and are running (e.g. on the original client)


## Advanced: Using gRPC Protos

When Roxal is built with `ROXAL_ENABLE_GRPC=ON`, you can import Protocol Buffer schemas at runtime. Supply the directory containing your `.proto` files with `-p` (or set `ROXALPATH`) when running scripts:

```bash
./roxal -p compiler/grpc/protos my_grpc_script.rox
```

### Importing a proto

```php
import roxal_examples.*

var req = EchoRequest(payload=Everything(text="hi"))
var svc = EverythingService("127.0.0.1:50051")
var reply = svc.Echo(req)
print(reply.payload.text)
```

`import packagename.*` exposes the generated message types, enums, and services inside a module named for the proto `package` (or the filename stem if none is declared). The older `packagename.proto.*` form still works for backward compatibility.

### Type mapping

| Protobuf type                     | Roxal type                    |
|-----------------------------------|-------------------------------|
| `double`, `float`                 | `real`                        |
| `int32`, `sint32`, `uint32`, etc. | `int`                         |
| `bool`                            | `bool`                        |
| `string`                          | `string`                      |
| `bytes`                           | `string` (raw UTF-8)          |
| `enum`                            | Roxal `enum` type             |
| `message Foo`                     | object type `Foo`             |
| `repeated T`                      | `list` of the mapped `T` type |

Nested messages become nested Roxal object types, so you can treat them like any other object—read or assign fields, pass them to functions, or store them in collections.

A message or enum declared inside a proto message is a nested type of that message's type: `Outer.Inner(...)`, `Outer.Kind.KIND_A`. It is known only through its parent, so two messages can each declare a `Status`.

A message-valued field that isn't set is `nil`, both in a message you build and in a response. A set message with nothing in it is an object, not `nil`. So of the members of a `oneof`, the one that is set is the one that isn't `nil` (for message-valued members; a scalar member has its default value when unset).

Proto enums are emitted as real Roxal enum types, so you can refer to labels such as `Color.COLOR_RED` directly, compare them, or pass them wherever an enum is expected.

### Services as actors

Each proto `service` is emitted as a Roxal actor type. Actor instances expose:

* `init(addr="127.0.0.1:50051", opts=dict)` to configure the target endpoint and optional channel arguments (`timeout_ms`, keep-alive settings, max message sizes, etc.).
  * The `metadata` option is a dict of strings sent with every call of the service, unary or streaming, as gRPC metadata: `SomeService(addr, {'metadata': {'authorization': "Bearer {token}"}})`. Keys are case-insensitive. A key or value that gRPC wouldn't accept is refused when the service is created.
* One method per RPC. Invoking `svc.SomeRpc(req)` queues the call on the actor thread and returns a future that resolves to the RPC response. If the gRPC status is not `OK`, the future raises a Roxal `RuntimeException` -- an `UnavailableError` when the server is unreachable or overloaded (`UNAVAILABLE`) or the call ran past its deadline (`DEADLINE_EXCEEDED`), a `ProgramException` for application-level status codes -- whose `detail` dict captures the gRPC status code/name/message.

RPC methods accept flattened parameters that mirror the request message fields, plus an optional `request` parameter. All of the field parameters default to `nil`, so you can call an RPC with only the fields you care about:

```php
var svc = EverythingService()
var resp = svc.Echo(payload=Everything(text="hi"))
// or reuse an existing request:
var req = EchoRequest(payload=Everything())
resp = svc.Echo(request=req)
```

If `request` is provided, the per-field parameters are ignored. Under the hood the method constructs a fresh request instance, populates the fields you specified, and sends it across gRPC. Because services and messages live in the proto package module, you can import and use them just like any other Roxal code.

Responses are flattened in the opposite direction when possible: if the RPC's response message has exactly one field, the future resolves to the field value instead of the wrapper object. If the response message is empty (has no fields) the future resolves to `nil`, allowing callers to `wait` on the RPC even though there is no payload. Responses with multiple fields continue to return the full response object.

### Streaming RPCs

gRPC streaming RPCs are supported using Roxal signals. Signals naturally represent streams: setting a signal's value sends a message, and stopping a signal closes the stream.

**Server streaming** (server sends multiple responses):

```php
// Proto: rpc ServerStream(Request) returns (stream Response);
var responseSignal = svc.ServerStream(count=5)
wait(for=responseSignal)  // Wait for future to resolve to signal

when responseSignal changes as evt:
    print("Received: " + evt.value)

// Check if stream is still active
if responseSignal.running:
    print("Stream still open")

// Wait for stream to end
wait(1s)
```

The RPC returns a future that resolves to a signal. Each server message updates the signal's value, triggering `when ... changes` handlers (a message equal to the one before it sets the same value, which is not a change). When the server closes the stream, the signal's `.running` property becomes `false`. Stopping the signal yourself -- `responseSignal.stop()` -- cancels the call.

**Client streaming** (client sends multiple requests):

```php
// Proto: rpc ClientStream(stream Request) returns (Response);
var inputSignal = signal(0, StreamRequest(value=1))
var responseFuture = svc.ClientStream(value=inputSignal)

// Send messages by setting the signal
inputSignal.set(StreamRequest(value=10))
inputSignal.set(StreamRequest(value=20))

// Close the client stream
inputSignal.stop()

// Get the final response
var response = wait(for=responseFuture)
print("Sum: " + response.value)
```

When any RPC parameter is a signal, the call becomes a streaming RPC. Each `.set()` on the input signal sends a new request message. Calling `.stop()` on all input signals closes the client side of the stream.

**Bidirectional streaming**:

```php
// Proto: rpc BiStream(stream Request) returns (stream Response);
var inputSignal = signal(0, StreamRequest(value=1))
var outputSignal = svc.BiStream(value=inputSignal)
wait(for=outputSignal)

// Send and receive concurrently
when outputSignal changes as evt:
    print("Server sent: " + evt.value)

inputSignal.set(StreamRequest(value=5))
inputSignal.set(StreamRequest(value=10))
inputSignal.stop()  // Done sending

// Wait for server to finish
wait(500ms)
```

**Signal properties for streaming**:

| Property/Method | Description |
|-----------------|-------------|
| `.running`      | `true` while the stream is active, `false` after stream ends (any signal: whether a source signal is running) |
| `.stop()`       | Close the client side of the stream (for input signals); cancel the call (for a server stream's signal) |
| `.set(value)`   | Send a new message on the stream (for input signals) |

A function returning a server-streaming call, lifted into a dataflow network, puts each message on its output rather than the signal; a new input waits for the stream to end, or with `on_input = 'restart'` on that output cancels it (see *Nodes whose result is a stream*).


## Advanced: DDS Integration

Roxal can import DDS IDL (`.idl`) when built with `-DROXAL_ENABLE_DDS=ON`. An import like `import HelloWorldData` will locate `HelloWorldData.idl`, generate Roxal types (structs/enums), constants, and typedef aliases, and expose them as a module. Built-in functions live in the `dds` module (participants, topics, readers/writers, and convenience reader/writer signals).

`#include` directives in IDL are searched in the order: the directory of the file containing it, then each module search path. Every distinct top-level IDL module in the parse becomes its own Roxal module.

### ROS 2 interop: the `@ros` import annotation

Annotating an IDL import with `@ros` (on the line directly above the import) applies ROS 2 (`rmw_cyclonedds`) wire-name mangling to every parsed type at import time: `pkg::msg::Type` becomes `pkg::msg::dds_::Type_` — the name a ROS 2 node actually uses on the DDS wire. Types are exposed under the mangled path (`sensor_msgs.msg.dds_.Image_`) with the stock names kept as aliases (`sensor_msgs.msg.Image`). Topic names are mangled per call via the `dds.ros_*` helpers (`/image_raw` → `rt/image_raw`):

```roxal
@ros
import Image      // stock ROS sensor_msgs/msg/Image.idl
import dds

rsig = dds.ros_reader_signal('/image_raw', sensor_msgs.msg.dds_.Image_)
when rsig changes as evt:
  print("frame {evt.value.width}x{evt.value.height}")
```

- `ros_topic(name)` — ROS topic → DDS topic (`/x` → `rt/x`)
- `ros_type_name(path)` — ROS type path → DDS type name (`sensor_msgs/msg/Image` → `sensor_msgs::msg::dds_::Image_`)
- `ros_reader_signal(...)` / `ros_writer_signal(...)` — `reader_signal`/`writer_signal` with the topic name mapped via `ros_topic()`

A given `.idl` file must be imported with a consistent profile (mixing `@ros` and plain imports of the same file is an error).

Supported IDL subset (aligned with the ROS 2 profile): structs (final/appendable/mutable), enums, optional fields, bounded/unbounded strings and sequences, fixed-size arrays (including arrays of enums/structs), typedefs, and consts. 64-bit ints map to Roxal `int`. Known unsupported/unsupported-to-parse: unions, maps, bitsets/bitmasks.

Common `dds` functions

- `create_participant(domain_id=0, qos=nil)`
- `create_topic(participant, name_or_type, msg_type, qos=nil)`
- `create_writer(participant, topic, qos=nil)`
- `create_reader(participant, topic, qos=nil)`
- `write(writer, msg)`
- `read(reader)` (takes one sample or returns nil)
- `close(handle_or_obj)` (participant/topic/reader/writer)
- Convenience: `writer_signal(name, msg_type, participant=nil, qos=nil, initial=nil)` and `reader_signal(name, msg_type, participant=nil, qos=nil, initial=nil)` create participant/topic/writer/reader as needed and return a Roxal signal.
- Lower level signal helpers: `create_writer_signal(writer, initial=nil)` and `create_reader_signal(reader, initial=nil)` wrap existing entities.

QoS dict keys supported (strings, case-insensitive):
- `reliability`: `"reliable"` or `"best_effort"`
- `durability`: `"volatile"` or `"transient_local"`
- `history`: number (depth) or dict `{kind: "keep_last"/"keep_all", depth: N}`
- `deadline_ms`, `lifespan_ms`, `latency_budget_ms`
- `liveliness`: dict `{kind: "automatic"/"manual_by_topic"/"manual_by_participant", lease_ms: N}`
- `ownership`: `"shared"` or `"exclusive"`
- `partition`: list of strings

Quick examples

Basic pub/sub:
```roxal
import HelloWorldData
import dds

p = dds.create_participant()
t = dds.create_topic(p, "Hello", HelloWorldData.Msg)
w = dds.create_writer(p, t)
r = dds.create_reader(p, t)

m = HelloWorldData.Msg()
m.userID = 7
m.message = "hi"
dds.write(w, m)
print(dds.read(r).message)
```

Signals (auto-create participant/topic):
```roxal
import HelloWorldData
import dds

wsig = dds.writer_signal("SignalTopic", HelloWorldData.Msg)
rsig = dds.reader_signal("SignalTopic", HelloWorldData.Msg)

var msg = HelloWorldData.Msg()
msg.userID = 99
msg.message = "hello via signal"
wsig.set(msg)  // publishes

when rsig changes as evt:
  print("received {evt.value.message}")
```

Custom QoS:
```roxal
var qos = {
  'reliability': 'reliable',
  'history': { 'kind': 'keep_last', 'depth': 5 },
  'deadline_ms': 100
}
t = dds.create_topic(p, "QoSTopic", HelloWorldData.Msg, qos)
```



## Advanced: Image Processing (media)

When Roxal is built with `ROXAL_ENABLE_MEDIA=ON`, the `media` module provides image loading, manipulation, and conversion for use with neural network inference pipelines or general image processing.

### Loading and Saving Images

```roxal
import media

var img = media.Image("photo.jpg")
print(img.width())     // e.g. 640
print(img.height())    // e.g. 480
print(img.channels())  // 3 (RGB)

img.write("output.png")             // save as PNG
img.write("output.jpg", quality=90) // save as JPEG (quality 1-100)
```

Image format (PNG or JPEG) is detected from the file extension. Internally, images are stored as tensors with shape `[H, W, C]` in uint8 (0-255) or float32 (0.0-1.0) format.

### Creating Images from Tensors

You can create an image from a tensor (e.g. to save a neural network output as an image):

```roxal
import media

// Create a 256x256 grayscale mask
var mask_data = tensor(256, 256, 1, dtype='uint8')
// ... fill in pixel values ...

var mask_img = media.Image(source=mask_data)
mask_img.write("mask.png")
```

### Geometric Transforms

All transforms modify the image in-place:

```roxal
import media

var img = media.Image("photo.jpg")

img.resize(320, 240)        // resize to 320x240 (bilinear interpolation)
img.crop(10, 20, 100, 100)  // crop 100x100 region from (10, 20)
img.pad(1024, 1024)         // pad with zeros (black) to 1024x1024, original at top-left

img.flip_horizontal()       // mirror left-right
img.flip_vertical()         // mirror top-bottom
img.rotate90()              // rotate 90 degrees clockwise
img.rotate180()
img.rotate270()
```

The `pad()` method is useful for neural networks that require fixed-size square inputs (e.g. SAM2 requires 1024x1024). Resize the longest side first, then pad to fill the remaining space:

```roxal
import media
import math

var img = media.Image("photo.jpg")
var scale = 1024.0 / math.fmax(real(img.width()), real(img.height()))
img.resize(int(real(img.width()) * scale), int(real(img.height()) * scale))
img.pad(1024, 1024)
```

### Color and Brightness Adjustments

```roxal
img.grayscale()         // convert to single-channel grayscale
img.brightness(1.5)     // brighter (>1.0) or darker (<1.0)
img.contrast(1.2)       // more contrast (>1.0) or less (<1.0)
img.saturation(0.0)     // desaturate (0=gray, 1=unchanged, >1=vivid)
```

### Format Conversion and Normalization

```roxal
img.to_float()           // uint8 (0-255) → float32 (0.0-1.0)
img.to_uint8()           // float32 (0.0-1.0) → uint8 (0-255)
img.normalize(mean=[0.485, 0.456, 0.406], std=[0.229, 0.224, 0.225])  // ImageNet normalization (must be float32)
```

### Preparing Images for Neural Networks

The `to_tensor()` method converts an image to the `[1, C, H, W]` tensor format expected by most neural networks, combining uint8→float32 conversion and optional normalization in one step:

```roxal
import media
import ai.nn

var img = media.Image("photo.jpg")
img.resize(224, 224)

// Without normalization (just converts to [1, 3, 224, 224] float32)
var input = img.to_tensor()

// With ImageNet normalization (common for ResNet, YOLO, DETR, SAM2, etc.)
var input = img.to_tensor(mean=[0.485, 0.456, 0.406], std=[0.229, 0.224, 0.225])

var model = ai.nn.Model("classifier.onnx")
var output = model.predict(input)
```

### API Reference

#### Image Type

| Method | Description |
|--------|-------------|
| `Image(path, source=nil, channels=0, bytes=nil)` | Create from file path, source tensor, or `bytes`: an encoded PNG or JPEG image in memory (a list of bytes, or a 1-D `uint8` tensor), its format told by its first bytes. `channels`: 0=auto, 1=gray, 3=RGB, 4=RGBA. A corrupt or truncated image raises. |
| `write(path, quality=95)` | Save to PNG or JPEG (detected from extension). `quality` applies to JPEG. |
| `encode(format='jpeg', quality=95)` | The image encoded in memory, `'jpeg'` or `'png'`: a list of bytes (e.g. for `base64_encode`, a socket, or `Image(bytes=...)`). Needs `uint8` pixels; JPEG takes 1 or 3 channels. |
| `width()` | Image width in pixels. |
| `height()` | Image height in pixels. |
| `channels()` | Number of channels (1=gray, 3=RGB, 4=RGBA). |
| `resize(width, height)` | Resize using bilinear interpolation. In-place. |
| `crop(x, y, width, height)` | Crop rectangular region. `(x,y)` is top-left. In-place. |
| `pad(width, height)` | Pad with zeros to target size. Original at top-left. In-place. |
| `flip_horizontal()` | Mirror left-right. In-place. |
| `flip_vertical()` | Mirror top-bottom. In-place. |
| `rotate90()` | Rotate 90 degrees clockwise. In-place. |
| `rotate180()` | Rotate 180 degrees. In-place. |
| `rotate270()` | Rotate 270 degrees clockwise. In-place. |
| `grayscale()` | Convert to single-channel grayscale. In-place. |
| `brightness(factor)` | Adjust brightness (>1 brighter, <1 darker). In-place. |
| `contrast(factor)` | Adjust contrast (>1 more, <1 less). In-place. |
| `saturation(factor)` | Adjust saturation (0=gray, 1=unchanged, >1=vivid). In-place. |
| `to_float()` | Convert uint8 (0-255) to float32 (0.0-1.0). In-place. |
| `to_uint8()` | Convert float32 (0.0-1.0) to uint8 (0-255). In-place. |
| `normalize(mean, std)` | Per-channel normalization: `(pixel - mean[c]) / std[c]`. Must be float32. In-place. |
| `to_tensor(mean=nil, std=nil)` | Return `[1, C, H, W]` float32 tensor for neural network input. Optional `mean`/`std` lists apply per-channel normalization. |


## Advanced: Audio (media)

The `media` module also provides audio: decoding files to tensors, mixed low-latency playback, WAV encoding, and microphone capture.

At the first use of `play()` (or `record()`) the platform backend library (ALSA/PulseAudio/...) is loaded dynamically. A machine with no audio support runs everything except actual playback/capture.

### Loading and Playing Clips

```roxal
import media

var clip = media.Audio("alert.wav")   // .wav, .mp3 or .flac
print(clip.frames())      // number of sample frames
print(clip.channels())    // 1 = mono, 2 = stereo
print(clip.rate)          // sample rate in Hz (from the file)
print(clip.duration())    // seconds

clip.play()               // fire-and-forget: mixes with anything already playing

var h = clip.play(volume=0.8, pan=-0.3)  // returns a Playback handle
h.set_volume(0.5)         // live adjustment of this instance
print(h.playing())        // true while audible
h.stop()

var music = media.Audio("theme.mp3")
var m = music.play(loop=true)            // repeats until stopped
```

Decoding always produces a float32 tensor of shape `[frames, channels]` in `clip.data`. Each `play()` starts an *independent* mixed instance — overlapping plays of the same clip just work, and losing the handle is fine (the instance plays to completion on its own). Playback raises if no output device is available; guard optional sound with `media.audio_available()`, which probes without raising:

```roxal
if media.audio_available():
  media.Audio("beep.wav").play()
```

### Creating Clips from Tensors

A clip can be built from raw PCM samples in a tensor — uint8 (unsigned 8-bit, 128 = silence), int16, or float32 (-1.0 to 1.0), shaped `[frames, channels]` or just `[frames]` for mono. `rate=` is required:

```roxal
import media
import math

// Synthesize a 440 Hz tone, one second at 22050 Hz
var rate = 22050
var samples = []
for i in range(0:rate):
  samples.append(0.3 * math.sin(2.0 * math.pi * 440.0 * (i * 1.0) / rate))

var tone = media.Audio(source=tensor(shape=[rate], data=samples, dtype='float32'), rate=rate)
tone.play()
```

This is also the path for game-style sound banks (e.g. PCM lumps from a WAD file: `media.Audio(source=lump_tensor, rate=11025)`).

### Writing and Recording

```roxal
clip.write("out.wav")     // WAV only; sample format follows the tensor dtype

// Record 3 seconds from the default microphone. Blocks the calling thread
// while recording (call it from an actor method to record in the background).
var rec = media.record(3s, rate=16000, channels=1)   // duration: time quantity or seconds
print(rec.duration())     // 3.0 — float32 [frames, channels] tensor, e.g. for speech models
```

Because clips are tensors, recorded or decoded audio feeds directly into `ai.nn` model pipelines and general tensor processing.

### API Reference

#### Audio Type

| Method | Description |
|--------|-------------|
| `Audio(path='', source=nil, rate=0)` | Create from a file (`.wav`/`.mp3`/`.flac` — decodes to float32 `[frames, channels]`, rate read from the file) or from a PCM tensor (`source` uint8/int16/float32 with `rate` in Hz required). |
| `data` | The sample tensor, shape `[frames, channels]`. |
| `rate` | Sample rate in Hz. |
| `frames()` | Number of sample frames. |
| `channels()` | Number of channels (1=mono, 2=stereo). |
| `duration()` | Clip length in seconds. |
| `write(path)` | Encode to WAV; sample format matches the tensor dtype (uint8/int16/float32). |
| `play(volume=1.0, pan=0.0, loop=false)` | Start an independent mixed instance and return a `Playback` handle. `pan` is -1 (left) to 1 (right). Opens the audio device on first use; raises if none. |

#### Playback Type

| Method | Description |
|--------|-------------|
| `stop()` | Stop this instance immediately (no-op if already finished). |
| `playing()` | True while this instance is still audibly playing. |
| `set_volume(volume)` | Adjust this instance's volume live (1.0 = as started). |

#### Module Functions

| Function | Description |
|--------|-------------|
| `audio_available()` | True if an audio output device can be opened. Never raises. |
| `record(duration, rate=16000, channels=1)` | Record from the default capture device; `duration` is a time quantity (`3s`, `500ms`) or a number of seconds. Blocks the calling thread (not other actors); returns a float32 `Audio` clip. Raises if no capture device. |

See `examples/hello_audio.rox` for a runnable example (speech playback plus tensor-synthesized chime).


## Advanced: Neural Network Inference (ai.nn)

When Roxal is built with `ROXAL_ENABLE_AI_NN=ON` (which implies `ROXAL_ENABLE_ONNX=ON`), the `ai.nn` module provides neural network inference via ONNX Runtime. Models are loaded from `.onnx` files and can run on CPU or GPU (CUDA). Inference is asynchronous — `predict()` returns a future that auto-resolves when results are accessed. Model outputs are tensors that integrate directly with Roxal's signal/dataflow engine, enabling reactive model pipelines.

### Loading and Running a Model

```roxal
import ai.nn

var model = ai.nn.Model("mnist-8.onnx")

# Inspect the model
print(model.inputs())   // [{name: "Input3", shape: [1, 1, 28, 28], dtype: "float32"}, ...]
print(model.outputs())  // [{name: "Plus214_Output_0", shape: [1, 10], dtype: "float32"}, ...]
print(model.device())   // "cpu" or "cuda"

# Create a 28x28 input image (digit "1": vertical stroke)
var img = tensor(1, 1, 28, 28, dtype='float32')
var r = 4
while r <= 23:
  img[0, 0, r, 13] = 1.0
  img[0, 0, r, 14] = 1.0
  r = r + 1

# Run inference
var output = model.predict(img)

# output is a tensor with shape [1, 10] — one score per digit
# Find the predicted digit (argmax)
var best = 0
var best_score = output[0, 0]
var i = 1
while i < 10:
  if output[0, i] > best_score:
    best = i
    best_score = output[0, i]
  i = i + 1

print(best)  // 1

model.close()
```

A model served by an NVIDIA Triton server loads the same way from a `triton://host[:port]/model` source, and is then used exactly as above: `ai.nn.Model("triton://192.168.1.20:8001/mnist")`.
The source is an ordinary string, so the server can come from a variable: `ai.nn.Model("triton://{server}/mnist")`.
See *Models Served by Triton* below.

### Device Selection

By default, `load()` uses GPU (CUDA) when available, falling back to CPU. The `device` parameter overrides this:

```roxal
var model_gpu = ai.nn.Model("model.onnx")                    // auto (GPU if available)
var model_cpu = ai.nn.Model("model.onnx", device='cpu')      // force CPU
var model_cuda = ai.nn.Model("model.onnx", device='cuda')    // request GPU (error if unavailable)
```

The `warmup` parameter (default `true`) runs an initial dummy inference to warm caches:

```roxal
var model = ai.nn.Model("model.onnx", device='cpu', warmup=false)  // skip warm-up
```

### Multi-Input and Multi-Output Models

For models with multiple inputs, pass a dict (by name) or a list (by position):

```roxal
var model = ai.nn.Model("add-sub.onnx")  // inputs: a, b — outputs: sum_out, diff_out

var a = tensor(1, 3, dtype='float32')
a[0, 0] = 10.0
a[0, 1] = 20.0

var b = tensor(1, 3, dtype='float32')
b[0, 0] = 1.0
b[0, 1] = 2.0

# Dict-based (by input name)
var results = model.predict({'a': a, 'b': b})
print(results[0][0, 0])  // 11 (sum)
print(results[1][0, 0])  // 9  (diff)

# List-based (by position)
var results2 = model.predict([a, b])
```

When a model has multiple outputs, `predict()` returns a list of tensors. For single-output models, it returns a single tensor.

The output count is part of a model's `predict` signature: a model with N
outputs gets a `predict` declared `-> [tensor, ...]` with N entries (one output
declares `-> tensor`), exactly as if you had written a typed function by hand
(see *Nodes with several outputs*). `help(model.predict)` returns it. This is
what makes a multi-output model wire into a dataflow network as a node with N
output signals, below.

### Chaining Models

Model outputs are tensors that can be passed directly as inputs to another model. When both models run on GPU, intermediate tensors stay in GPU memory with no copies:

```roxal
var encoder = ai.nn.Model("encoder.onnx")
var decoder = ai.nn.Model("decoder.onnx")

var input = tensor(1, 10, dtype='float32')
input[0, 0] = 1.0
input[0, 3] = 42.0

var mid = encoder.predict(input)     // output tensor (GPU if available)
var result = decoder.predict(mid)    // GPU→GPU, zero-copy

print(result[0, 0])
print(result[0, 3])

encoder.close()
decoder.close()
```

### Reactive Inference with Signals

The `predict()` method integrates with Roxal's signal/dataflow engine. When called with a signal argument, it creates a derived signal that automatically re-runs inference whenever the input signal changes:

```roxal
import ai.nn

var model = ai.nn.Model("mnist-8.onnx")

# Create a source signal for input images (10 Hz)
var empty = tensor(1, 1, 28, 28, dtype='float32')
var input_sig = signal(10, empty)

# Create a derived prediction signal — re-runs model automatically on input change
var output_sig = model.predict(input_sig)

# React to new predictions
var predictions = []
when output_sig changes as evt:
  var out = evt.value
  # ... compute argmax to get predicted digit ...
  predictions.append(best)

input_sig.run()

# Update the input — the model re-runs automatically
var img1 = tensor(1, 1, 28, 28, dtype='float32')
# ... draw digit "1" ...
input_sig.set(img1)
wait(500ms)

# Update again — triggers another prediction
var img0 = tensor(1, 1, 28, 28, dtype='float32')
# ... draw digit "0" ...
input_sig.set(img0)
wait(500ms)

for p in predictions:
  print(p)  // 1, 0
```

### Signal-Based Model Chains

Signals chain naturally through multiple models, creating reactive GPU pipelines:

```roxal
import ai.nn

var model_a = ai.nn.Model("encoder.onnx")
var model_b = ai.nn.Model("decoder.onnx")

# Build signal chain: input → model_a → model_b
var initial = tensor(1, 10, dtype='float32')
var input_sig = signal(10, initial)
var mid_sig = model_a.predict(input_sig)      // derived signal
var output_sig = model_b.predict(mid_sig)     // chained derived signal

when output_sig changes as evt:
  print(evt.value)

input_sig.run()

# Setting input propagates through the entire chain automatically
var input = tensor(1, 10, dtype='float32')
input[0, 3] = 42.0
input_sig.set(input)
wait(300ms)
```

A multi-output model lifts to a node with one signal per output, so the
declaring destructure names them directly. No per-model wrapper function is
needed; the arity comes from the model's own declared signature:

```roxal
var detector = ai.nn.Model("dfine_nano_fp32.onnx")   // outputs: logits, boxes
var frame = signal(0, tensor(1, 3, 640, 640, dtype='float32'))
var [logits, boxes] = detector.predict(frame)       // two derived signals
var best = argmax(logits)                           // downstream nodes as usual
```

When models run on GPU, intermediate tensors stay on GPU throughout the signal chain — no CPU round-trip.

To choose which outputs `predict` returns, and in what order, name them: `outputs=['logits', 'pred_boxes']` returns those two in that order, and `outputs=['logits']` makes a single-output `predict`. `outputs()` and the number of derived signals follow the selection.

### When Inference Fails

`predict` checks its input against the model before anything runs: a missing or unknown input name, the wrong dtype or an incompatible shape raises at the call. An inference that then fails while running raises too, when its result is used, so `try`/`except` catches it.

In a dataflow network, an inference node that fails ends the run, as any node whose body raises does -- with one exception. A failure that only means "not now", an `UnavailableError` (a model server unreachable, or too slow for its deadline), makes the node **keep its last outputs**: one warning is printed, the rest of the network carries on with the last result, and the node delivers again once the server answers. It retries by itself, even when its input never changes.

### Models Served by Triton

In builds with Triton support (`ROXAL_ENABLE_TRITON`), a model can run on an [NVIDIA Triton Inference Server](https://github.com/triton-inference-server/server) -- on this machine or another -- instead of in the script's own process:

```roxal
var detector = ai.nn.Model("triton://gpu-rack:8001/dfine", outputs=['logits', 'pred_boxes'],
                           timeout=200ms)
var frame = signal(0, tensor(1, 3, 640, 640, dtype='float32'))
var [logits, boxes] = detector.predict(frame)     // as for any model

when detector.available becomes false:
    print("detector unreachable: using its last result")
```

The source is `triton://host[:port]/model[?version=N]` (the port defaults to 8001, Triton's gRPC port); the model is whatever the server has under that name. Everything else works as for a model run in the process -- `predict` plainly or lifted into a network, `inputs()`, `outputs()` -- with a few differences:

* **Name the outputs.** Triton lists a model's outputs in its own order, which need not be the ONNX file's: without `outputs=`, `predict` returns them in the server's order (see `outputs()`), so `var [logits, boxes] = ...` could silently bind them the wrong way round.
* **`timeout`** (a time quantity or seconds, default 1 s) bounds each inference. Past it, the call fails with `UnavailableError` -- so a network node keeps its last outputs rather than stalling.
* **`available`** is a bool signal, false while the server is unreachable or too slow, true again once it answers (for a model run in the process it is always true).
* `Model(...)` contacts the server: an unreachable server raises `UnavailableError`, a model it does not have a `ProgramException`. `device` must be `'auto'` (the server decides), there is no warm-up, and outputs come back as CPU tensors.
* **Which server.** `model.server_info()` is the server the model loaded from -- `{kind: 'triton', name: 'triton', version: '2.62.0', extensions: [...]}` -- and `ai.nn.server_info('host[:port]')` asks a server directly, before loading anything. Error messages name it too (`... at gpu-rack:8001 (triton 2.62.0): ...`). No version is required: the protocol Roxal uses is the same from Triton 23.01 on.

#### Text and Bytes

Triton's `BYTES` tensors (`TYPE_STRING` in a model's configuration) hold elements of any length -- text, JSON, an encoded image. Roxal has no tensor type for them: `inputs()`/`outputs()` show their dtype as `'bytes'`, and their values are strings and byte lists.

* **In:** an element is a `string` (sent as its UTF-8), a list of bytes, or a 1-D `uint8` tensor; a list of elements is a batch. A list of bytes -- `[]` included -- is one element.
* **Out:** each element is a string, and a bytes output is ONE string when the model declares it to hold exactly one element (`[1]`, `[]`), else a list of strings -- decided by the declaration, never by a particular reply. An element that is not valid UTF-8 fails the call; name such outputs in `Model(..., binary=['out'])` to get them as byte lists instead.
* **Optional inputs.** A Triton model may declare inputs optional: leave them out of a `predict` dict. A single value binds the model's one required input; a list in input order gives every input, or just the required ones. (So a list given to a model with optional inputs is positional: pass a batch by name, `{'text': [...]}`.)

```roxal
var llm = ai.nn.Model("triton://gpu-rack/qwen3_vl", outputs=['text_output'])   // a vLLM-backend model
var answer = llm.predict({'text_input': prompt, 'image': base64_encode(img.encode('jpeg'))})
```

#### Streaming Models

A *decoupled* Triton model answers each request with a stream of responses -- Triton's vLLM backend does, one per piece of generated text. For such a model `predict` returns a future that resolves, with the first response, to a **signal**: each response sets it to what `predict` on an ordinary model would return, and it stops running (`.running` becomes false) after the last. Stopping it -- `reply.stop()` -- cancels the call.

```roxal
var reply = llm.predict({'text_input': prompt, 'stream': yes})   // yes: a bool tensor [1] holding 1
wait(for=reply)                       // the first piece
print(reply.value[0], end='')
when reply changes as e:              // each later piece
    print(e.value[0], end='')
```

The stream is a signal, and a signal changes only when its value does: a response equal to the one just before it -- the same piece of text twice in a row -- is not a change, and a `changes` handler does not see it.

For a streaming model `timeout` is the longest wait for the next response, the first included (default 30 s: a language model's first words wait on the server's queue). In a dataflow network a lifted `predict` on such a model carries each response on its output, as any function returning a signal does; a new input waits for the reply in progress unless the output's `on_input` is `'restart'` (see *Nodes whose result is a stream*).

### Deploying a Model File to a Triton Server

Where a model runs can be an option of the model rather than a different model: give `Model` the model's *file* and a `server`, and Roxal deploys it there and then uses it like any `triton://` model.

```roxal
var det = ai.nn.Model("models/dfine_nano.onnx", outputs=['logits', 'pred_boxes'])                    // in this process
var det = ai.nn.Model("models/dfine_nano.onnx", outputs=['logits', 'pred_boxes'], server="gpu-rack") // on that server
```

* **The server** is an address, `'host[:port]'` (a host name or an IP; the port defaults to 8001), and must be started with `--model-control-mode=explicit` -- otherwise it loads only its own models, and `Model(...)` says so.
* **What is deployed:** an `.onnx` file (with the external-data files it names, as ONNX models over 2 GB have), a TensorRT `.plan` (built for the server's TensorRT version and GPU), a TorchScript `.pt` (it needs `config=`, below), an OpenVINO `.xml` with its `.bin`, or a directory of a model's files (a Python model, anything else).
* **Once per content.** The model is served as `roxal.<file name>.<hash of its content>`. If the server already serves that -- an earlier run, another program -- Roxal uses it as it is; change the file and it is deployed afresh.
* **How it gets there.** Roxal uploads the files (up to 2 GB in all), unless the server shares a directory with this machine that it serves as a model repository: then the files are placed there (hard-linked if they can be, else symlinked, else copied) and the server loads them by name -- no size limit, nothing over the network. Tell Roxal about such a directory once per machine with the environment variable `ROXAL_TRITON_REPOSITORIES="gpu-rack=/mnt/gpu-rack-models;localhost:8001=~/roxal-triton"` (or `roxal --triton-repository SERVER=DIR`, or an embedding host's `triton.repositories` setting), or from a script with `ai.nn.use_repository(server, directory)`.
* **`config`** (with `server=`) is a dict overriding Triton's model configuration -- `config={'max_batch_size': 8}`, or `{'instance_group': [{'kind': 'KIND_GPU', 'count': 2}]}`. Triton fills in the rest from the model. It is part of the content: another configuration is another deployment.
* **Unloading.** A deployed model stays on the server (others may share it) until `model.unload()` takes it off -- `unload(remove=true)` also deletes its files from the shared directory. `close()` never unloads. `model.deployment()` says how it was deployed: `{server, name, transport, repository}`, `transport` being `'upload'`, `'repository'` or `'reused'`.
* **Security.** A server in explicit mode loads models from anyone who can reach its port -- Python models included, which is running code on that machine. Run it so only on a trusted network.

### API Reference

#### Module Functions

| Function | Description |
|----------|-------------|
| `tensor_device(t)` | Return the device where a tensor resides (`'cpu'` or `'cuda'`). |
| `memory_info(device='auto')` | Return memory info dict: `{device, total, free, used}` (bytes). |
| `server_info(address)` | Ask the Triton server at `'host[:port]'` or `'triton://host[:port]'` who it is: `{kind, name, version, extensions}`. `kind` is how Roxal reached it (`'triton'`); the rest is the server's own description. Raises `UnavailableError` if it cannot be reached. |
| `use_repository(server, directory)` | For this run, deploy models to `server` through `directory`: a directory, as this machine sees it, that the server serves as a model repository. `directory=nil` goes back to `ROXAL_TRITON_REPOSITORIES` / the `triton.repositories` setting. |

#### Model Type

| Method | Description |
|--------|-------------|
| `Model(path, device='auto', warmup=true, outputs=nil, timeout=nil, server=nil, config=nil, binary=nil)` | Load an ONNX model, or a Triton-served one (`'triton://host[:port]/model'`). Device: `'auto'`, `'cpu'`, or `'cuda'` (Triton: `'auto'` only). Set `warmup=false` to skip initial warm-up inference. `outputs`: the output names `predict` returns, in that order. `timeout`: how long a Triton inference may take (default 1 s; for a streaming model, between responses, default 30 s). `server`: deploy the model file to that Triton server and run it there; `config`: with `server`, a dict overriding Triton's model configuration. `binary`: bytes outputs to return as byte lists rather than strings. |
| `predict(input)` | Run inference. Input: a tensor (or a string, for a text input), a dict `{name: value}`, a list in input order, or a signal. Returns the output (or a list if several): a tensor, or for a bytes output a string or a list. With a signal input, returns a derived signal, or one derived signal per output for a multi-output model (`var [a, b] = model.predict(sig)`). Declared with one return per model output: `tensor`, `string` or `list`. For a streaming (decoupled) model, a future resolving to a signal of the responses. |
| `inputs()` | Return list of input descriptors: `[{name, shape, dtype, optional}, ...]` (dtype `'bytes'` for a text/bytes input) |
| `outputs()` | Return list of output descriptors: `[{name, shape, dtype}, ...]` |
| `device()` | Return execution device string (`'cpu'`, `'cuda'`, or `'triton'`). |
| `server_info()` | The server a Triton model loaded from, as `ai.nn.server_info()` describes it; `nil` for a model run in this process. |
| `close()` | Release model session and free resources. Predicts still queued fail with "model closed"; one already running finishes. |
| `deployment()` | How this program deployed the model with `server=`: `{server, name, transport, repository}`; `nil` for any other model. |
| `unload(remove=false)` | Take a model deployed with `server=` off its server, and close it; `remove=true` also deletes its files from the shared directory. Raises for other models. |
| `available` | A bool signal: whether the model's Triton server answers (always true for a model run in this process). |


## Advanced: Calling C Libraries (FFI)

Roxal can call functions in native shared libraries directly, without writing a
native module. Load a library with `sys.loadlib()` (relative paths resolve
against the script's directory), then declare each C function as a stub
`func`/`proc` carrying a `@cfunc` annotation. The body is the placeholder `_`.

```roxal
import sys
mylib = sys.loadlib('./mylib.so')

@cfunc(lib=mylib, cname='cstrlen', args='const char* s', ret='int')
func mystrlen(s: string) -> int:
  _

print(mystrlen('hello'))    # 5
```

`@cfunc` arguments:

* `lib` — the library handle from `loadlib` (required)
* `cname` — the C symbol name (defaults to the Roxal function name)
* `args` — comma-separated C parameter list; parameter names are optional
* `ret` — C return type (defaults to `void`)
* `free` — name of a C function in the same library to call when a returned
  pointer handle is garbage collected (a finalizer, e.g. `free='mat_release'`)
* `blocking` — `true` parks the calling thread as GC-quiescent during the C
  call (for calls that block or run long; see below)

**Argument types.** Scalars: `float`, `double`/`real`, `bool`, and signed and
unsigned integers of all widths (`int8_t` … `int64_t`, plus `int`, `long`,
`size_t`, `intptr_t`, …). Strings: `const char*` (passed by copy) and `char*`
(mutable; changes are written back to the Roxal string). Structs: a `@cstruct`
type name, by value or by pointer (`MyStruct*`, with out-param write-back).
Pointers to primitives (`int32_t*`, `double*`, …) pass a scalar *in* by
address. A `const` qualifier on any pointer marks it read-only.

**Out-parameters.** A C function returns values through a pointer argument only
when that argument is something Roxal can mutate in place — the callee writes
into the object itself, not into a copy:

| Declare | Pass | Result |
|---|---|---|
| `MyStruct*` (a `@cstruct` type) | an instance | fields updated in place |
| `double*`, `int32_t*`, … | a tensor of matching dtype | elements updated in place |
| `char*` | a string | contents written back |

Passing a plain Roxal **scalar variable** to `int32_t*`/`double*` does *not*
work in the out direction: the value is passed in correctly, but the write-back
lands on the argument copy and the caller's variable is unchanged. For a single
scalar out-param use a 1-element tensor:

```roxal
@cfunc(lib=mylib, cname='get_size', args='void* h, int32_t* out')
func get_size(h, out) -> int:
  _

var n = tensor([1], dtype='int32')
get_size(h, n)
print("{n[0]}")
```

Roxal cannot receive an **opaque handle** through an out-parameter: there is no
conversion from a written-back pointer value to a `foreignptr`. A C API in the
`f(args..., Thing** out)` style — or the very common `f(args..., Error** err)`
error convention — therefore needs a small C shim that returns the handle
instead (see `modules/realsense/shim/` for a worked example). Passing `nil` for
a `T**` parameter is rejected rather than silently passed as NULL, which would
crash the callee as it wrote through it.

**Opaque handles.** An argument declared `void*` (or any unrecognized pointer
type) accepts a `foreignptr` handle, `nil` (passed as NULL), or a tensor (see
below). A return type of `void*`/`SomeType*` produces a `foreignptr` (or `nil`
for NULL). With `free=`, the handle's C destructor runs automatically when the
handle is collected — this is how bindings avoid manual memory management.

**Tensors as C buffers.** Passing a tensor where a primitive pointer is
declared hands the C function the tensor's raw data buffer, zero-copy. The
tensor dtype must match the C element type (`uint8_t*` ↔ `'uint8'`,
`float*` ↔ `'float32'`, `double*` ↔ `'float64'`, …); a mismatch is a runtime
error. Mutable pointers trigger copy-on-write first, so in-place C mutation has
exactly the same visibility semantics as `t[i] = x`; `const T*` buffers are
passed without copying. A `void*` argument accepts any tensor regardless of
dtype.

```roxal
@cfunc(lib=mylib, cname='scale_f64', args='double* buf, int n, double k')
proc scale(t, n: int, k: real):
  _

var d = tensor([3], [1.0, 2.0, 3.0])
scale(d, 3, 2.5)          # d is now [2.5, 5.0, 7.5], in place
```

**Return values.** `char*`/`const char*` returns become Roxal strings (copied;
NULL → `nil`). A `@cstruct` type name returns a struct by value as a new object
instance. 64-bit integers round-trip exactly.

**C structs.** Declare with `@cstruct` on an object type; use `@ctype` to pin a
field's C type, including fixed arrays (`'double[4]'`), nested structs, struct
pointers, and `void*` fields (which surface as `foreignptr`). An optional
`arch=32|64` selects pointer size/layout for cross-compilation scenarios.

**Blocking calls and the GC.** Collections are stop-the-world: a thread deep
in a long C call cannot reach a safepoint, so by default it delays any
garbage collection (and transitively, threads waiting on one) until the call
returns. Mark such declarations with `blocking=true` — camera reads, model
loads, anything that blocks or runs long — and the calling thread parks as
GC-quiescent for the duration of the C call: collections proceed without it,
and the call resumes only after any in-flight collection finishes. Keep the
flag off for quick calls (it costs two lock operations per call).

Limitations: no callbacks (C calling back into Roxal), no varargs, POSIX
(`dlopen`) platforms only. FFI marshalling errors are runtime errors. Loaded
libraries stay mapped until process exit (finalizers registered with `free=`
may run at any GC point, including shutdown).

The `opencv` module (`modules/opencv/init.rox`) is the reference example of a
complete pure-Roxal binding built this way.

## Advanced: Computer Vision (opencv)

The `opencv` module binds OpenCV 5 as pure Roxal over a small generated C shim
(no native module in the roxal binary — the reference example of an FFI
binding). Images are uint8 tensors of shape `[height, width, channels]` in RGB
order — the same convention as `media.Image` and `qt.FrameView` — so tensors
flow between all three without conversion.

```roxal
import opencv.*

var img = imread('photo.jpg')                 # uint8 [H, W, 3] RGB tensor
var edges = canny(gaussian_blur(grayscale(img), 5, 1.5), 50.0, 150.0)
imwrite('edges.png', edges)
```

Coverage: image I/O and in-memory codecs, the imgproc filter/morphology/edge
family, drawing, geometric transforms, contours, camera + video file capture
and writing, ArUco markers with pose, camera calibration (chessboard and
ChArUco), hand-eye calibration, stereo calibration/rectification/depth, ORB
features and matching, homography/affine estimation.

**Full documentation: `modules/opencv/opencv-guide.md`** (API guide) and
`modules/opencv/README.md` (architecture and building). Examples:
`examples/opencv-blobs.rox`, `examples/opencv-camera.rox`.

## Advanced: Source & Dataflow Introspection (inspect)

The `inspect` module is the stable surface for tools, editors and IDEs: it
parses Roxal source into a tree of plain Roxal *mirror node* objects (one class
per AST node kind, e.g. `inspect.BinaryOp`, `inspect.IfStatement`), lets you
edit that tree with ordinary assignment, renders it back to source, compiles
it, inspects the live dataflow network, and reflects over live module members
and callables.

```roxal
import inspect

var tree = inspect.parse('var x = 1 + 2   # sum\n')
var decl = tree.decls_or_stmts[0]        # VarDecl mirror node
print(decl.name)                         # x
print(decl.trailing_comment)             # '# sum'
var e = decl.initializer                 # BinaryOp
print("{e.op} {e.lhs.value} {e.rhs.value}")   # + 1 2

e.op = '*'                               # edit: plain property assignment
e.rhs = inspect.parse_expression('z - 4')     # splice a parsed fragment
print(inspect.unparse(tree), '')         # var x = 1 * (z - 4)   # sum
inspect.compile(tree, 'scratch')()       # compile the edited tree and run it
```

Every node carries source positions (`start_line`/`start_col`/`end_line`/
`end_col`; lines from 1, columns from 0, end inclusive — stale after edits),
a `parent` back-reference, `deduced_type` (best-effort), `kind()` and
`children()`, and comment decorations at statement granularity
(`leading_comments`, `trailing_comment`, `blank_lines_before`,
`File.end_comments`) so editors round-trip comments. `inspect.walk(node)`
returns the subtree preorder; `inspect.node_fields(kind)` returns a
machine-readable field schema for structural editors. Nodes construct with
named arguments: `inspect.BinaryOp(op='+', lhs=..., rhs=...)`.

Parsing entry points: `parse(source, name, tolerant)` (whole program;
`tolerant=true` returns `{tree, errors}` where the tree is *partial* — damaged
statements pruned, intact ones kept — for in-progress buffers),
`parse_file(path)`, and the fragment parsers `parse_expression` /
`parse_statement` / `parse_declaration`. `unparse(node)` renders canonical
source (normalized formatting, comments re-emitted; `parse(unparse(t))` is
structurally equal to `t`). `compile(file_tree, name)` returns a callable that
runs the program's top level. `compile` is not available to the main script of
a program a real-time host is driving (it raises an error you can catch); call
it from an actor there.

Live dataflow introspection is read-only and safe: `sig.network()` returns the
connected subnetwork (`Network` → `DataflowNode` → `Port`) and `sig.info()`
per-signal details — these are *signal methods* because a plain function call
with a signal argument would itself be lifted into a dataflow node (for the
same reason, avoid comparing signals while inspecting: `sig != nil` lifts a
comparison node into the network). `inspect.networks()` and
`inspect.signals()` enumerate. Nodes and signals carry stable `id`s and
`src_name`/`src_line`/`src_col` creation provenance, correlating the live
graph back to the program text. Signals returned by inspect are borrowed
references: reading `.value`/`.name` is always safe and dropping them never
tears down network parts.

Runtime reflection is the third surface, over *live objects* rather than source
text: `inspect.members(module)` lists a module's members as `Member` objects
(`name`, `value`, `kind`, `annotations`), `inspect.signatures(callable)` returns
one `Signature` per overload (parameters, return types, `annotations`), and
`inspect.call(callable, args, named)` calls something with an argument list only
known at runtime. `inspect.calling_module()` gets the caller's own module.

Annotations are reported for *every* kind of member, not just callables: a
module-level `var`, `const` or `type` keeps its annotations at runtime and
through the bytecode cache, so a tool can act on `@df(x=10) var a = 1` without
re-parsing the source (and can read a module that was loaded from its `.roc`,
where there is no source tree at all). Arguments are evaluated — literals, lists
and dicts of those, negated numbers, suffixed literals like `2s`, and bare names
(resolved as module variables, then globals) — so `m.annotation('df').arg('x')`
yields `10`, not text. That restricts what an annotation argument may be: a
non-literal such as `@meta(f())` is a compile error, on a declaration exactly as
it already was on a function. `Member` and `Signature` share the
`annotation(name)` / `has(name)` helpers. A declaration's own annotations win
over any on the value it holds, so `@a var f = some_closure` reports `@a`.

Mirror-field naming: C++ camelCase becomes snake_case; names that collide with
grammar keywords are adjusted (`function` for `func`, `becomes_expr`,
`extends_type`, `implements_types`, `Port.sig`).

The mirror classes and converters are generated — after changing `core/AST.h`,
run `python3 tools/inspect-gen/generate.py` (a strict verifier fails loudly on
any drift; `--check` for CI-style diffing).

## Builtin Modules & Functions Reference

The functions in the sys module are always globally available (- as if `import sys.*` were used).  See `sys.rox`.

### sys

#### Variables
* `args` - list of command-line arguments passed to the script (not including the script filename)
* `platform` - the host this VM is running on: `"linux"`, `"windows"`, `"macos"` or `"wasm"` (const)
* `features` - list of compiled-in feature names, e.g. `["fileio", "regex", ...]` — the same list `roxal --version` prints (const). Prefer capability checks (`"regex" in sys.features`) over switching on `platform`; they port better.
* `realtime` - `true` only when the embedding host runs the VM under a real-time scheduler. This is declared by the host (via `VM::setRealtimeHost(true)` before VM construction), not detected (const)

#### Functions
* `print(value='', end='\n', flush=false, here=false, channel='stdout')` - send the string representation of `value` plus `end` to an output channel. `stdout` and `stderr` are built in; applications embedding Roxal may define additional nonempty channel names of up to 128 UTF-8 bytes. In the standalone CLI, custom channels are written to stdout. `flush=true` requests prompt delivery of the complete print record. During a remote actor call, output returns to the originating caller by default; `here=true` sends it to the actor host's local output sink instead.
* `len(v)` - return the length of `v` if applicable
* `help(fn)` - return signature and doc string for `fn`
* `clone(v)` - deep copy `v`
* `wait(duration=nil, s=0, ms=0, us=0, ns=0, for=nil)` - pause execution for the specified time and optionally await a single future afterwards. Prefer time quantities such as `250ms` or `1s`; numeric seconds such as `0.5` are also accepted. Named-unit arguments are also supported. The function returns `nil` for a pure delay, the resolved value for a future, or the supplied nonfuture value after any delay. Do not mix `duration` with `s/ms/us/ns`.
* `allof(...items)` - returns a future that resolves when all input items resolve. Resolved value is a list of values in argument order. Each item may be a future, event type, or bool signal; arg can be a single awaitable or a list (flattened one level). Empty input resolves to `[]`.
* `anyof(...items)` - returns a future that resolves when the first input resolves. Resolved value is a dict `{"index": i, "value": v}`. Same input rules as `allof`. Empty input raises.
* `defined(name)` - true if `name` resolves as a global — a builtin or native. A script's own top-level declarations are *not* globals, and neither are imported module names. This is exactly the scope a separately compiled program gets, so it is the check to make before running generated code that mentions a name: an unresolved global is a fatal runtime error and cannot be caught afterwards
* `stacktrace()` - return the current call stack as a list
* `serialize(value, protocol='default')` - serialize `value` to a packed byte list. The stream carries a small header (magic byte + format version). The format is transient (like Python's `pickle`): it is meant for round-tripping within the same build, not long-term storage or cross-version exchange.
* `deserialize(bytes, protocol='default')` - reconstruct a value from bytes produced by `serialize`. Requires the header and only accepts the current format version — a headerless or older-version stream is rejected with a clear error (it is not migrated).
* `to_bytes(v, width=0, endian='little')` - reinterpret a scalar as a list of bytes. Source may be `bool` (1 byte), `byte` (1 byte), `int` (width 1/2/4/8 two's-complement; default 8), `real` (width 4 for IEEE float32 downcast, or 8 for IEEE double; default 8), or `string` (UTF-8 bytes; width must be 0). `endian` is `'little'` (default) or `'big'`.
* `base64_encode(data, url_safe=false)` - `data` (a list of bytes, a string -- its UTF-8 bytes -- or a `uint8` tensor) as base64 text (RFC 4648, padded); `url_safe=true` uses `-` and `_` for `+` and `/`.
* `base64_decode(text, url_safe=false)` - the bytes base64 `text` encodes, as a packed list of bytes (`from_bytes(b, dtype=string)` for text). Whitespace is skipped and padding optional; any other character outside the alphabet raises.
* `from_bytes(bytes, dtype=real, endian='little', signed=true)` - reinterpret a list of bytes as the requested type. `dtype` is a type value (preferred — `int`, `real`, `bool`, `string`) or the equivalent string (`'int'`, `'real'`, `'bool'`, `'string'`). `int` accepts length 1/2/4/8; result is always Roxal `int`. `real` accepts length 4 (IEEE float32 upcast to double) or length 8 (IEEE double). `bool` reads 1 byte (nonzero → true). `string` UTF-8 decodes. `signed` only applies when `dtype=int` for widths < 8: `signed=true` (default) sign-extends the input; `signed=false` zero-extends — useful for unsigned hardware registers (e.g. a 16-bit register `0xFFFF` reads as `-1` with `signed=true`, `65535` with `signed=false`). `endian` accepts `'little'` / `'big'` (alias `'network'`). Round-trip: `from_bytes(to_bytes(v, width=w), dtype=...)` recovers `v` for valid widths.
* `bits_to_bytes(bits, msb_first=true)` - pack a list of `bool` (or 0/1) bits into a list of byte. Result length is `ceil(len(bits)/8)` with the final byte zero-padded. `msb_first=true` (default) puts the first bit in each byte's MSB — matching the `byte([8 bits])` constructor convention. `msb_first=false` puts the first bit in the LSB.
* `bytes_to_bits(bytes, msb_first=true)` - unpack a list of byte into a list of `bool` of length `8 * len(bytes)`. The `msb_first` flag matches `bits_to_bytes`.
* `lshift(v, n)` - arithmetic left shift; `0 <= n < 64`. Equivalent to `v * 2^n` modulo 2^64.
* `rshift(v, n)` - arithmetic right shift (sign-preserving); `0 <= n < 64`.
* `to_json(value, indent=true, json5=false)` - convert value to a JSON string. With `json5=true` emits JSON5: object keys are unquoted when they look like ECMAScript identifiers (`[A-Za-z_$][A-Za-z0-9_$]*`), and non-finite numbers are written as the JSON5 literals `NaN`, `Infinity`, `-Infinity`. Dict insertion order is preserved in the output.
* `from_json(json)` - parse JSON or JSON5 string into a value (JSON5 is a strict superset of JSON). JSON5 inputs may use `//` and `/* */` comments, trailing commas, unquoted ECMAScript identifier keys, single-quoted strings, `\xNN` and line-continuation string escapes, leading `+`, leading `.5` and trailing `5.` numbers, hex literals (`0xFF`), and `Infinity` / `-Infinity` / `NaN`. Object key order from the source is preserved when round-tripping back through `to_json`. Comment preservation across a round trip is not supported.
* `to_xml(value, indent=true, mode='auto')` - convert XML-shaped value to an XML string (requires build with `ROXAL_ENABLE_XML=ON`, otherwise raises at runtime)
* `from_xml(xml, mode='compact', preserve_whitespace=false)` - parse XML string into a value (requires build with `ROXAL_ENABLE_XML=ON`, otherwise raises at runtime)
  * `mode='compact'` returns element dicts with `tag`, optional `attrs`, optional `text`, and child tags as keys
  * `mode='raw'` returns `{tag, attrs, children}` where `children` preserves ordered child elements and text nodes
  * compact XML reserves the keys `tag`, `attrs`, and `text`; use raw mode if those names appear as child elements
* `list.append(value)` - add `value` to the end as a single element (a list argument is added as one nested element). Mutates in place.
* `list.extend(other)` - append each element of the list `other` (the in-place counterpart of `list + other`). Mutates in place. `other` must be a list.
* `list.insert(index, value)` - insert `value` before `index`. Negative indices count from the end; out-of-range indices clamp to the start/end. Mutates in place.
* `list.remove(value)` - remove the first element equal to `value`. Raises an error if not present (guard with `list.remove(x) if x in list`). Mutates in place.
* `list.pop(index=-1)` - remove and return the element at `index` (default: the last). Raises an error if the index is out of range. Mutates in place.
* `list.reserve(n)` - hint that the list will hold at least `n` elements, pre-allocating capacity to avoid incremental reallocation while appending. Does not change the list's length or contents. Mutates in place (rejected on a `const` list).
* `filter(items, predicate)` - return a new list containing elements for which `predicate(element)` returns true; predicate can optionally take `(element, index)`. Also a list method: `list.filter(predicate)`
* `map(items, transform)` - return a new list with `transform(element)` applied to each element; transform can optionally take `(element, index)`. Also a list method: `list.map(transform)`
* `reduce(items, reducer, initial)` - reduce list to a single value by calling `reducer(accumulator, element)` for each element; reducer can optionally take `(accumulator, element, index)`. Also a list method: `list.reduce(reducer, initial)`
* `sort(items, algorithm='powersort', comparator=nil, ascending=true)` - sort a mutable list in place. `powersort` is the stable default; `quicksort` is an unstable, iterative three-way quicksort. With no comparator, elements are ordered using `<`, including a user type's overloaded `operator<`. A comparator is a function `(a, b) -> bool` that returns true when `a` precedes `b`; `ascending=false` reverses that relation while preserving equal-element order under Powersort.
* `sorted(items, algorithm='powersort', comparator=nil, ascending=true)` - return a shallow sorted copy, leaving the input list and its element objects unchanged. It accepts the same algorithms and ordering options as `sort`.
* `upper(s)` - return `s` with all letters uppercased (Unicode-aware; e.g. `'straße'` → `'STRASSE'`). Also a string method: `s.upper()`
* `lower(s)` - return `s` with all letters lowercased (Unicode-aware. Also a string method: `s.lower()`
* `capitalize(s)` - return `s` with the first character uppercased and the rest lowercased (Unicode-aware; matches Python `str.capitalize`). Also a string method: `s.capitalize()`
* `title(s)` - return `s` with the first letter of each word uppercased and the rest lowercased (Unicode-aware word boundaries; matches Python `str.title`). Also a string method: `s.title()`
* `Time` - timestamp object; use `Time.wall_now(tz='local')`, `Time.steady_now()`, or `Time.parse(...)` to construct and call instance methods like `format(...)`, `components(...)`, `diff(other)`, `seconds()`, and `microseconds()`
* `TimeSpan` - duration object; construct via `TimeSpan(...)` or `TimeSpan.from_fields(...)`, query parts with `split()`, `seconds()`, `microseconds()`, and totals such as `total_seconds()` or `human()`
* `clock(freq)` - create a clock signal at `freq`
* `signal(freq, initial)` - create a source signal
* `typeof(value)` - return the type of `value`
* `loadlib(path)` - load a native library from `path`
  * relative paths are resolved against the directory of the executing script
* `source_dir()` - absolute directory of the calling function's source file (for locating data files shipped with a module)
* `module_paths()` - the module search paths used by `import`, in order (ROXALPATH entries, `--module-paths` entries, then the built-in defaults)

#### quantity

A dimensional physical quantity type for type-safe unit handling.  Stores a real value in SI canonical units (meters, kilograms, seconds, radians) with a dimension vector tracking Length, Time, Mass, and Angle exponents.  Arithmetic operators perform automatic dimensional analysis.

**Construction via literal suffixes** (globally available):

| Suffix | Unit | Dimension |
|--------|------|-----------|
| `m`, `cm`, `mm`, `um`/`μm` | meters, centimeters, millimeters, micrometers | Length |
| `in`, `ft`, `mil` | inches, feet, thousandths of an inch | Length |
| `kg`, `g`, `mg` | kilograms, grams, milligrams | Mass |
| `lb`, `oz` | pounds, ounces | Mass |
| `s`, `ms`, `us`/`μs` | seconds, milliseconds, microseconds | Time |
| `min`, `hr` | minutes, hours | Time |
| `rad`, `deg`, `°` | radians, degrees | Angle |
| `m/s`, `cm/s`, `mm/s` | velocity | Length/Time |
| `m/s^2`, `m/s²` | acceleration | Length/Time² |
| `m/s^3`, `m/s³`, `mm/s^3`, `mm/s³` | jerk | Length/Time³ |
| `N` | Newtons | Force |
| `Nm`, `N·m` | Newton-meters | Torque |
| `rad/s`, `deg/s` | angular velocity | Angle/Time |
| `rad/s^2`, `rad/s²`, `deg/s^2`, `deg/s²` | angular acceleration | Angle/Time² |
| `rad/s^3`, `rad/s³`, `deg/s^3`, `deg/s³` | angular jerk | Angle/Time³ |
| `%` | dimensionless ratio (stored as 0..1; `50%` → 0.5) | — |


**Operators:**
- `+`, `-`: require matching dimensions; raises exception on mismatch
- `*`, `/`: between quantities adds/subtracts dimension exponents (e.g., `Dist / Time → Velocity`)
- `*`, `/`: with a scalar scales the value, preserving dimensions
- Comparisons (`==`, `!=`, `<`, `>`, `<=`, `>=`): require matching dimensions
- `real(q)`: explicit conversion to real; raises exception unless dimensionless

**Property getters** — extract the value in a specific unit (raises exception if dimensions don't match):

*Length:* `.meters`, `.centimeters`, `.millimeters`, `.micrometers`, `.inches`, `.feet`, `.mils`
*Mass:* `.kilograms`, `.grams`, `.milligrams`, `.pounds`, `.ounces`
*Time:* `.seconds`, `.milliseconds`, `.microseconds`, `.minutes`, `.hours`
*Angle:* `.radians`, `.degrees`

**Dimension introspection** — read-only boolean properties for classifying a quantity at runtime:

`.is_dimensionless`, `.is_length`, `.is_time`, `.is_mass`, `.is_angle`,
`.is_linear_velocity`, `.is_angular_velocity`,
`.is_linear_acceleration`, `.is_angular_acceleration`,
`.is_linear_jerk`, `.is_angular_jerk`,
`.is_force`, `.is_torque`

**String display:** `quantity` implicitly converts to string, choosing the most natural unit for the magnitude (e.g., `0.005m` displays as `5mm`). Angles display with the degree symbol (e.g., `90°`). Unknown dimension combinations display using SI unit symbols with Unicode superscript exponents (e.g., `1ms⁻³`).

#### Internal (likely to be removed or renamed)
* `_clock()` - return process time in seconds
* `_threadid()` - return the current thread id
* `_stackdepth()` - depth of the current call stack
* `_runtests(suite)` - run builtin tests named by `suite`
* `_weakref(value)` - create a weak reference to `value`
* `_weak_alive(value)` - true if weak reference is still valid
* `_strongref(value)` - convert weak reference back to strong reference
* `_engine_stop()` - stop the dataflow engine
* `_df_graph()` - textual representation of the dataflow graph
* `_df_graphdot(title='')` - graphviz dot of the dataflow graph

### math

Additional mathematical operations.
Use `import math` or `import math.*`.  See `math.rox`.

* `sin(x)` - sine of `x`
* `cos(x)` - cosine of `x`
* `tan(x)` - tangent of `x`
* `asin(x)` - arc sine of `x`
* `acos(x)` - arc cosine of `x`
* `atan(x)` - arc tangent of `x`
* `atan2(y, x)` - arc tangent of `y/x`
* `sinh(x)` - hyperbolic sine of `x`
* `cosh(x)` - hyperbolic cosine of `x`
* `tanh(x)` - hyperbolic tangent of `x`
* `asinh(x)` - inverse hyperbolic sine
* `acosh(x)` - inverse hyperbolic cosine
* `atanh(x)` - inverse hyperbolic tangent
* `exp(x)` - `e` raised to `x`
* `log(x)` - natural logarithm of `x`
* `log10(x)` - base-10 logarithm of `x`
* `log2(x)` - base-2 logarithm of `x`
* `sqrt(x)` - square root of `x`
* `cbrt(x)` - cube root of `x`
* `ceil(x)` - smallest integer greater than or equal to `x`
* `floor(x)` - largest integer less than or equal to `x`
* `round(x)` - round `x` to nearest integer
* `trunc(x)` - truncate fractional part of `x`
* `fabs(x)` - absolute value of `x`
* `hypot(x, y)` - square root of `x*x + y*y`
* `fmod(x, y)` - floating point remainder of `x/y`
* `remainder(x, y)` - IEEE remainder of `x/y`
* `fmax(x, y)` - maximum of `x` and `y`
* `fmin(x, y)` - minimum of `x` and `y`
* `pow(x, y)` - `x` raised to the power `y`
* `fma(x, y, z)` - fused multiply-add
* `copysign(x, y)` - `x` with the sign of `y`
* `erf(x)` - error function
* `erfc(x)` - complementary error function
* `exp2(x)` - `2` raised to `x`
* `expm1(x)` - `e**x - 1` with extra precision
* `fdim(x, y)` - positive difference of `x` and `y`
* `lgamma(x)` - log gamma of `x`
* `log1p(x)` - `log(1 + x)`
* `logb(x)` - exponent of `x`
* `nearbyint(x)` - round `x` to nearest integer
* `nextafter(x, y)` - next representable number after `x` toward `y`
* `rint(x)` - round `x` using current rounding mode
* `tgamma(x)` - gamma function of `x`
* `identity(n)` - `n` by `n` identity matrix
* `zeros(r, c)` - `r` by `c` matrix of zeros
* `ones(r, c)` - `r` by `c` matrix of ones
* `dot(a, b)` - dot product of two vectors
* `cross(a, b)` - cross product of two 3-element vectors
* `relu(x)` - rectified linear unit: `max(0, x)` applied element-wise (works on scalar, vector, matrix, or tensor)
* `softmax(x)` - softmax function: `exp(x_i) / sum(exp(x_j))` (works on vector or 1D tensor)
* `argmax(x)` - index of the largest element (works on a vector or a tensor of any rank, counting in row-major order)
* `argmax(x, axis=n)` - reduce along one axis instead: an int32 tensor of indices with that axis removed, so classifier scores `[1, classes, h, w]` become a class map `[1, h, w]` with `axis=1`. A negative axis counts from the end; a tie keeps the lowest index
* `fnv1a64(data, seed=nil)` - the FNV-1a 64-bit hash of a string's UTF-8 bytes or a tensor's raw bytes, as an int (so it may be negative). A fast identity for content, not cryptographic. `seed` continues from an earlier result: `fnv1a64(b, seed=fnv1a64(a))` hashes `a`'s bytes followed by `b`'s
* `min(x)` - minimum element value (works on vector, matrix, tensor, or list)
* `max(x)` - maximum element value (works on vector, matrix, tensor, or list)
* `sum(x)` - sum of all elements (works on vector, matrix, tensor, or list)

### fileio

Functions for read & writing files and managing files, directories & paths.
Use `import fileio` or `import fileio.*`.  See `fileio.sys`.
(only available when built with cmake option ROXAL_ENABLE_FILEIO is on)

Calls are **synchronous by default**: `var text = fileio.read_file(p)` just
works, and errors show up at the call site. A call in progress holds up only
the script (or actor) that made it — everything else, including signals and
other actors, keeps running. `read`, `read_line`, `read_file`, `write`,
`flush` and `close` also take `async:bool=false`; passing `async=true` returns
a **future** immediately instead, useful to overlap I/O with other work or for
fire-and-forget writes — consume it with `wait(for=...)` (which passes
non-futures through, so the same code works in either mode). Operations on one
handle happen in call order in both modes; to make a write visible through a
*different* handle (e.g. `read_file` by path), `flush` or `close` first, as
with any buffered I/O.

* `open(path, append=false, write=false, format='text')` - open a file and return handle (write access is enabled automatically when `append` is true)
* `close(file, async=false)` - close a file handle after pending writes complete
* `is_open(file)` - true if handle is open
* `more_data(file)` - true if more data can be read
* `read(file, async=false)` - read available data from file
* `read_line(file, async=false)` - read a line of text
* `read_file(path, format='text', async=false)` - read entire file
* `write(file, data, async=false)` - write data to file
* `flush(file, async=false)` - flush buffered writes to the underlying file
* `file_exists(path)` - true if file exists
* `list_dir(path, details=false)` - sorted directory listing; directories carry a trailing `/`; nil if `path` is not a directory. With `details=true` each entry is a `stat()` dict plus `'name'` (no trailing `/`)
* `dir_exists(path)` - true if directory exists
* `create_dir(path, recurse=false)` - create a directory (optionally creating parents)
* `file_size(path)` - size of file in bytes
* `absolute_file_path(path)` - absolute path of file
* `path_directory(path)` - directory portion of path
* `path_file(path)` - file name portion of path
* `file_extension(path)` - extension of path
* `file_without_extension(path)` - path without the extension
* `delete_file(path)` - delete a file, returning true if it existed
* `delete_dir(path, recurse=false)` - delete a directory, optionally recursively

The functions above report failure as `false` or `nil`. The ones below
**raise** instead, so the reason is never lost:

* `rename(from, to, replace=false, async=false)` - move a file or directory
* `copy(from, to, recurse=false, replace=false, async=false)` - copy a file, or a directory tree with `recurse=true`
* `remove(path, recurse=false, async=false)` - remove a file, an empty directory, or any directory with `recurse=true`
* `stat(path, async=false)` - `{'kind': 'file'|'dir'|'other', 'size': bytes, 'mtime': seconds since the epoch}`, or `nil` if nothing is at `path`. `size` is 0 for a directory; `mtime` is `nil` where the filesystem cannot say (the browser's OPFS storage)
* `write_file(path, data, format='text', atomic=true, async=false)` - replace the whole content of `path` with `data` (a string, or a list of bytes with `format='binary'`)
* `file_tag(path, async=false)` - a tag of the file's content, for noticing that someone else changed it (see below)
* `content_tag(data)` - the tag `data` would have as a file's content

The error is a `FileIOException` (so `except e :RuntimeException:` catches it
too). Its message starts with a code, and `e.detail` has the pieces:

```php
try:
  fileio.rename('draft.txt', 'final.txt')
except e :FileIOException:
  print(e)                    // EEXIST: rename 'draft.txt' -> 'final.txt': target exists
  if e.detail['code'] == 'EEXIST':
    fileio.rename('draft.txt', 'final.txt', replace=true)
```

`e.detail` holds `'code'`, `'op'` (the function), `'path'`, `'path2'` (the
second path of `rename`/`copy`), `'reason'` (the message's last part) and,
when the operating system gave one, `'errno'`. The codes are `ENOENT` (no such
file or directory), `EEXIST` (already exists), `ENOTDIR`, `EISDIR`, `ENOTEMPTY`,
`EACCES` (permission denied -- in the browser also a file that another script
or tab has open for writing), `EBUSY`, `EXDEV`, `EINVAL` (an argument that makes no sense, like
moving a directory into itself) and `EIO` (anything else). With `async=true`
the error is raised where the future is consumed, by `wait(for=...)`.

An existing target is an error for `rename` and `copy` unless `replace=true`,
and `replace` only ever lets a file replace a file: it never replaces a
directory, and a directory never replaces a file.

**Atomic writes.** `write_file` writes a hidden sibling
`.<name>.tmp-<milliseconds>-<hex>`, makes sure it is on disk, and renames it
over `path`, so a reader sees the old content or the new one, never half of
it, and a failure leaves `path` as it was. `rename` is atomic too, within one
filesystem. Two things are not atomic: moving across filesystems, and moving a
directory in the browser (OPFS cannot move directories) -- both copy, then
delete the original. If the copy fails the original is untouched. In the
browser, replacing a file is itself two steps (remove, then move); if the page
dies between them, `path` is missing and its newest hidden sibling holds the
new content. `atomic=false` truncates and writes in place.

**Content tags.** `file_tag` hashes a file's bytes (FNV-1a, 64 bit) into a
string like `'779a65e7023cd2e7-11'` -- the hash in hex, then the byte count.
Read a file together with its tag, and before writing it back compare the tag
with `file_tag` again: if they differ, someone changed the file in between.
`content_tag(text)` gives the tag the file will have after
`write_file(path, text)`, and the tag of text you just read from a UTF-8
file, without reading the file again.


### regex

Regular expression support using PCRE2.
Use `import regex` or `import regex.*`. See `regex.rox`.
(only available when built with cmake option ROXAL_ENABLE_REGEX is on)

#### Module Functions

* `compile(pattern, flags='')` - compile a regex pattern and return a `Regex` object

#### Regex Type

The `Regex` type represents a compiled regular expression pattern.

**Constructor:**
* `Regex(pattern, flags='')` - create a new Regex from pattern string and optional flags

**Methods:**
* `test(str)` - return `true` if pattern matches anywhere in `str`
* `exec(str)` - execute match and return a dict with match details, or `nil` if no match

**Flags:**
| Flag | Description |
|------|-------------|
| `'i'` | Case-insensitive matching |
| `'m'` | Multiline mode (`^` and `$` match line boundaries) |
| `'s'` | Dotall mode (`.` matches newlines) |
| `'g'` | Global mode (affects `replace` behavior) |

**exec() Result:**

When `exec()` finds a match, it returns a dict containing:
* `'match'` - the full matched string
* `'index'` - the starting position of the match in the input string
* `'groups'` - a list of captured groups (excluding the full match)
* `'named'` - a dict of named capture groups (if any)

```php
import regex.*

var re = Regex('(\\w+)@(\\w+)')
var m = re.exec('user@host')
print(m['match'])   // "user@host"
print(m['index'])   // 0
print(m['groups'])  // ["user", "host"]

// Named capture groups
var reNamed = Regex('(?<year>\\d{4})-(?<month>\\d{2})')
var mNamed = reNamed.exec('2024-03-15')
print(mNamed['match'])  // "2024-03"
print(mNamed['named'])  // {"year": "2024", "month": "03"}
```

#### String Methods

* `upper()` - return the string with all letters uppercased (Unicode-aware; e.g. `'straße'.upper()` → `'STRASSE'`)
* `lower()` - return the string with all letters lowercased (Unicode-aware)
* `capitalize()` - return the string with the first character uppercased and the rest lowercased (Unicode-aware; matches Python `str.capitalize`)
* `title()` - return the string with the first letter of each word uppercased and the rest lowercased (Unicode-aware word boundaries; matches Python `str.title`)

Every build also has:

* `search(text)` - return the index of the first occurrence of `text`, or `-1` if not found
* `split(separator)` - split the string on `separator` and return a list

When the regex module is enabled these two accept either a `Regex` object or a
pattern string, and two more methods appear:

* `match(pattern)` - find matches and return a list, or `nil` if no match
* `replace(pattern, replacement)` - replace matches with `replacement` string

Splitting on a comma and finding a substring are ordinary string operations, so
they do not require the regex engine — a build with regex off (the wasm build,
for one) still has them, working on literal text. The two implementations agree
on every regex-free input, including the details: an empty field is kept
(`"a,,b"` gives three elements), a trailing separator does not add an empty one
(`"a,"` gives one), and splitting an empty string gives an empty list. Where they
differ is patterns: with regex on, `"a.b".split(".")` treats `.` as *any
character*; with it off, `.` is just a full stop. Pass a `Regex` object when you
mean a pattern.

```php
import regex.*

var str = 'hello world'

// Using Regex objects
print(str.search(Regex('world')))           // 6
print(str.match(Regex('\\w+')))             // ["hello"]
print(str.replace(Regex('world'), 'there')) // "hello there"

// Using plain string patterns (auto-compiled)
print('a,b,c'.split(','))                   // ["a", "b", "c"]
print('test123'.match('\\d+'))              // ["123"]
print('foo bar'.replace('bar', 'baz'))      // "foo baz"

// Global flag for replace-all
var str2 = 'foo bar boo'
print(str2.replace(Regex('o', 'g'), 'O'))   // "fOO bar bOO"
```

### socket

TCP and UDP socket networking support using POSIX sockets.
Use `import socket` or `import socket.*`. See `socket.rox`.
(only available when built with cmake option ROXAL_ENABLE_SOCKET is on - enabled by default)

**Key Design**: Blocking operations (`accept`, `connect`, `recv`, `recvfrom`, `gethostbyname`) return futures to avoid blocking. Use `wait(for=future)` or type conversion to resolve/wait.

#### Module Functions

* `tcp()` - create a TCP socket (SOCK_STREAM)
* `udp()` - create a UDP socket (SOCK_DGRAM)
* `gethostbyname(hostname)` - resolve hostname to IP address, returns `future<string>`

#### Socket Type

The `Socket` type represents a network socket for TCP or UDP communication.

**Methods:**

| Method | Returns | Description |
|--------|---------|-------------|
| `bind(host, port)` | bool | Bind socket to local address |
| `listen(backlog=5)` | bool | Start listening for connections (TCP) |
| `accept()` | future<[Socket, [host, port]]> | Accept incoming connection (TCP) |
| `connect(host, port)` | future<bool> | Connect to remote address (TCP) |
| `send(data)` | int | Send data on connected socket (immediate) |
| `recv(size=4096)` | future<string> | Receive data from connected socket |
| `sendto(data, host, port)` | int | Send data to address (UDP, immediate) |
| `recvfrom(size=4096)` | future<[data, host, port]> | Receive data with sender address (UDP) |
| `close()` | nil | Close the socket |
| `settimeout(seconds)` | nil | Set timeout (nil=blocking, 0=non-blocking) |
| `setsockopt(option, value)` | bool | Set socket option |
| `getsockname()` | [host, port] | Get local address |
| `getpeername()` | [host, port] | Get remote address |
| `fileno()` | int | Get underlying file descriptor |

**Socket Options** (for `setsockopt`):

| Option | Type | Description |
|--------|------|-------------|
| `'reuseaddr'` | bool | Allow address reuse (SO_REUSEADDR) |
| `'broadcast'` | bool | Allow broadcast (SO_BROADCAST, UDP) |
| `'keepalive'` | bool | Enable keepalive (SO_KEEPALIVE, TCP) |
| `'nodelay'` | bool | Disable Nagle algorithm (TCP_NODELAY) |
| `'rcvbuf'` | int | Receive buffer size |
| `'sndbuf'` | int | Send buffer size |

#### Examples

**TCP Echo Client:**
```php
import socket

var s = socket.tcp()
wait(for=s.connect("127.0.0.1", 8080))  // Wait for connection
s.send("Hello")
var response = wait(for=s.recv(1024))
print("Got: " + response)
s.close()
```

**TCP Echo Server:**
```php
import socket

var server = socket.tcp()
server.setsockopt("reuseaddr", true)
server.bind("0.0.0.0", 8080)
server.listen(5)

while true:
  client_hostport = server.accept()
  wait(for=client_hostport)
  [client, hostport] = client_hostport
  [host,port] = hostport
  print("Connection from {host}:{port}")
  var data = client.recv(1024)
  wait(for=data)
  client.send("Echo: " + data)
  client.close()
```

**UDP Send/Receive:**
```php
import socket

// Sender
var sender = socket.udp()
sender.sendto("hello", "127.0.0.1", 9000)
sender.close()

// Receiver
var receiver = socket.udp()
receiver.bind("0.0.0.0", 9000)
var data_host_port = receiver.recvfrom(1024)
wait(for=data_host_port)
[data, host, port] = data_host_port
print("Received '{data}' from {host}:{port}")
receiver.close()
```

**DNS Lookup:**
```php
import socket

var ip = socket.gethostbyname("example.com")
wait(for=ip)

print("IP: " + ip)  // e.g., "104.18.26.120"
```
