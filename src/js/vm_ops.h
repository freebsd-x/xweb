// The bytecode VM's instructions (vm.cc), shared with the JIT (jit.cc).

#pragma once

#include <cstdint>

namespace fbx::xweb::js {

enum Opc : uint32_t {
    OpSite,          // n                   : where errors are reported; a statement's step
    OpUndef,         // d
    OpNull,          // d
    OpTrue,          // d
    OpFalse,         // d
    OpEmpty,         // d                   : a let in its dead zone
    OpInt,           // d imm               : a small whole number
    OpConst,         // d k
    OpMov,           // d s
    OpLoadLex,       // d s n               : s, unless in its dead zone (n names it)
    OpCheckLex,      // s n                 : throws if s is in its dead zone
    OpThrowConst,    // n
    OpLoadFree,      // d n                 : a name from the closure's scopes, or a global
    OpLoadCallee,    // d this n            : the same, as a call's callee (a with's object as this)
    OpStoreFree,     // n s
    OpTypeofFree,    // d n
    OpDeleteFree,    // d n
    OpLoadThis,      // d
    OpGetNamed,      // d o n               : o.name (n a Member)
    OpGetElem,       // d o k
    OpSetNamed,      // o n v
    OpSetElem,       // o k v
    OpDeleteNamed,   // d o n
    OpDeleteElem,    // d o k
    OpBin,           // d a b op
    OpNot,           // d s
    OpNeg,           // d s
    OpPlus,          // d s
    OpBitNot,        // d s
    OpTypeof,        // d s
    OpToNumeric,     // d s
    OpInc,           // d s
    OpDec,           // d s
    OpAddInPlace,    // d s                 : d += s, a string appended where it is when it can be
    OpAppendFree,    // d n old r           : name += r for a closure's or global name, old read before r
    OpJump,          // t
    OpJumpIfTrue,    // s t
    OpJumpIfFalse,   // s t
    OpJumpIfNullish, // s t
    OpCall,          // d fn this start argc n
    OpCallArray,     // d fn this arr n     : arguments from an array (a spread)
    OpNew,           // d fn start argc n
    OpNewArray,      // arr start count  -> d is first
    OpArrayNew,      // d
    OpArrayPush,     // a s
    OpArraySpread,   // a s
    OpArrayHole,     // a
    OpNewObject,     // d
    OpDefineNamed,   // o n v               : n a Property
    OpDefineComputed,// o k v
    OpSetProto,      // o v
    OpObjSpread,     // o s
    OpTemplate,      // d n start
    OpRegex,         // d n
    OpNewSpread,     // d fn arr n          : new fn(...arr), arr the VM's own
    OpImport,        // d v                 : import(v), or import.meta (v none)
    OpTagStrings,    // d n                 : a tagged template's texts, as its tag is given them
    OpThrow,         // s
    OpReturn,        // s
    OpEndFinally,    // kind val outer_kind outer_val outer_start
    OpForInPrep,     // d s
    OpForInNext,     // it d t
    OpLoop,          // (a loop's back edge)
    OpLoadCap,       // d slot n            : a variable kept in the function's scope
    OpStoreCap,      // slot s n
    OpInitCap,       // slot s              : its declaration (out of its dead zone)
    OpAppendCap,     // d slot old r        : slot += r, appended where it is when it can be
    OpClosure,       // d n                 : a function or arrow expression, or a declaration
    OpClass,         // d n
    OpDefineMethod,  // o n k               : a method, getter or setter (k a computed key, or none)
    OpArguments,     // d
    OpNeedArguments, // d                   : made there, unless they have been (put off)
    OpArgLen,        // d a                 : arguments.length, not making them for it
    OpArgElem,       // d a k               : arguments[k]
    OpArgSync,       // a i s               : parameter i is s now: so is arguments[i], if it has one (mapped)
    OpParamSync,     // a i d               : and the other way: d is arguments[i], if it has one
    OpRestArgs,      // d from              : the arguments from `from` on, as an array
    OpJumpIfNotUndef,// s t
    OpCheckObjectCoercible, // s           : destructuring null or undefined is a TypeError
    OpIterGet,       // d s                 : an iterator record for s (as for-of and [a, b] = s)
    OpIterValue,     // d it                : its next value, or undefined when it's done
    OpIterNext,      // it d t              : its next value, or to t when it's done
    OpIterRest,      // d it                : what's left of it, as an array
    OpIterClose,     // it                  : closed, if it isn't done
    OpIterCloseFin,  // it kind             : at a finally: closed, its errors dropped if one is on its way
    OpObjRest,       // d s used            : s's own enumerable properties but the keys in the array `used`
    OpPushEnv,       // i                   : a block's scope (block_envs[i]'s names), for what closures see of it
    OpPopEnv,        //                     : back out of it
    OpCopyEnv,       //                     : a for (let ...) loop's next turn: a copy of this turn's
    OpSuperGet,      // d n k               : super.name (k none) or super[k], with this as receiver
    OpSuperSet,      // n k v
    OpSuperCall,     // d start argc arr    : super(...) in a derived constructor (arr: a spread's array, or none)
    OpNewTarget,     // d
    // d a b op: as OpBin, two numbers worked out here (anything else as OpBin does).
    OpBAdd,
    OpBSub,
    OpBMul,
    OpBBitAnd,
    OpBBitOr,
    OpBBitXor,
    OpBShl,
    OpBShr,
    OpBUShr,
    OpBLt,
    OpBGt,
    OpBLe,
    OpBGe,
    OpBStrictEq,
    OpBStrictNe,
    OpBDiv,
    OpBMod,
    OpBEq,           // == and != of two numbers (anything else as OpBin)
    OpBNe,
    // d a imm op: the same with a whole number for b (imm its int32 bits): `x >>> 7`, `i < 16`,
    // `h | 0` without loading the number into a register first.
    OpIAdd,
    OpISub,
    OpIBitAnd,
    OpIBitOr,
    OpIBitXor,
    OpIShl,
    OpIShr,
    OpIUShr,
    OpILt,
    OpIGt,
    OpILe,
    OpIGe,
    OpIStrictEq,
    OpIStrictNe,
    OpIMod,
    // a b t (b a register) or a imm t (imm a whole number's int32 bits): to t when a OP b
    // is true (…T) or false (…F). A condition tested where it's worked out: no boolean
    // made to be tested by the next instruction.
    OpJRStrictEqT,
    OpJRStrictEqF,
    OpJRLtT,
    OpJRLtF,
    OpJRLeT,
    OpJRLeF,
    OpJRGtT,
    OpJRGtF,
    OpJRGeT,
    OpJRGeF,
    OpJIStrictEqT,
    OpJIStrictEqF,
    OpJILtT,
    OpJILtF,
    OpJILeT,
    OpJILeF,
    OpJIGtT,
    OpJIGtF,
    OpJIGeT,
    OpJIGeF,
    OpJumpIfNotNullish, // s t
    OpJumpIfNull,    // s t                 : s === null
    OpJumpIfNotNull, // s t
    OpReturnUndef,   //                     : return undefined
    OpYield,         // d s                 : a generator's yield: d is what next() sends
    OpYieldStar,     // d s                 : yield* s
    OpAwait,         // d s
    OpTypeIs,        // d s k               : typeof s === a name (k & 7: which, as Runtime::typeOf has them; k & 8: !==)
    OpTakeItems,     // d v n t             : `[a, b] = v` of a plain array: its first n into d, d+1...; else to t
    OpCount,
};

}  // namespace fbx::xweb::js
