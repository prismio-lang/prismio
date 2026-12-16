// LLVM C API declarations used by the Prismio LLVM backend.
//
// Why this file exists: the official LLVM binary installer for Windows ships
// lib/LLVM-C.lib and bin/LLVM-C.dll but installs only two of the llvm-c headers
// (lto.h and Remarks.h). There is no llvm-c/Core.h to include, so the
// declarations we need are written out here.
//
// This is safe in the way that matters: we link against LLVM-C.lib, so every
// symbol name below is checked by the linker. A misspelled function is a build
// error, not a runtime surprise. Signatures are our responsibility, which is why
// this file stays as small as possible and why the whole thing is bypassed the
// moment real headers are available:
//
//     clang -DPRISMIO_LLVM_REAL_HEADERS ...
//
// With that flag the authoritative headers are used instead and they validate
// every signature for us. Keep the two paths interchangeable -- if you add a
// function here, make sure it also exists in the real API with the same shape.
//
// The C API is covered by LLVM's C API compatibility policy, so these
// declarations do not rot between releases the way the C++ API would.

#ifndef PRISMIO_LLVM_H
#define PRISMIO_LLVM_H

// Pinned LLVM version.
//
// A given Prismio release targets one LLVM major version. The C API is stable
// within a major version but not across them -- LLVMBuildGEP left for
// LLVMBuildGEP2, typed pointers became opaque, LLVMArrayType gained
// LLVMArrayType2 -- so "some LLVM is installed" is not good enough.
//
// This is checked at runtime rather than only at build time, because the
// failure that actually bites is a mismatch between the headers compiled
// against and the LLVM-C shared library loaded at run time. That combination
// links cleanly and then misbehaves in ways that look like compiler bugs.
// llvm-api-backend.c calls LLVMGetVersion() once at startup and refuses to run
// on a different major version.
//
// Keep this in step with DEFAULT_VERSION in tools/setup_llvm.py.
#ifndef PRISMIO_LLVM_EXPECTED_MAJOR
#define PRISMIO_LLVM_EXPECTED_MAJOR 23
#endif

#ifdef PRISMIO_LLVM_REAL_HEADERS

#include <llvm-c/Analysis.h>
#include <llvm-c/BitReader.h>
#include <llvm-c/BitWriter.h>
#include <llvm-c/Core.h>
#include <llvm-c/DebugInfo.h>
#include <llvm-c/Error.h>
#include <llvm-c/IRReader.h>
#include <llvm-c/LLJIT.h>
#include <llvm-c/Linker.h>
#include <llvm-c/Orc.h>
#include <llvm-c/Support.h>
#include <llvm-c/Target.h>
#include <llvm-c/TargetMachine.h>
#include <llvm-c/Transforms/PassBuilder.h>

// LLJIT/Orc are here and not in the fallback block below for the same reason
// DIBuilder is, and the reason is written out at that block: the linker checks
// names, never signatures, so hand-transcribing an API whose types are opaque
// handles passed by pointer buys a build that succeeds and a run that corrupts
// memory. `--jit` is a convenience; `--jit` that mostly works is not one.

// `-g` is compiled in only on this path, and deliberately.
//
// DIBuilder is ~20 functions whose parameter lists are long and mostly integers
// -- CreateCompileUnit alone takes twenty. The linker checks the *names* in the
// block below, never the signatures, so a transcription slip there does not
// fail to build: it produces a module whose DWARF is subtly wrong, which is the
// one outcome this feature must not have. A missing `-g` is an honest gap; a
// member offset four bytes from the field is a debugger confidently pointing at
// the wrong memory.
//
// The supported configuration is real headers -- tools/setup_llvm.py refuses an
// LLVM without include/llvm-c/Core.h -- so nothing that is actually verified
// loses anything. ir_debug_begin() says so out loud rather than emitting
// nothing and letting -g look as though it worked.
#define PRISMIO_DWARF 1

// Naming a target other than the host is compiled in on this path only, and for
// the same reason, though it is not debug info and a reader should not have to
// know the two coincide.
//
// Resolving a triple means initialising its backend, and a backend can only be
// initialised if it is linked. These are the ones the compiler links, so they are
// the `--target` triples it accepts; anything else is refused by name in
// ir_target_select() instead of guessed at. **tools/setup_llvm.py
// (TARGET_COMPONENTS) names the same set**: a target listed here and not linked
// fails the link, and one linked and not listed costs megabytes for nothing.
// Without PRISMIO_TARGETS the host is the only target that can be named.
#define PRISMIO_TARGETS 1
#define PRISMIO_LLVM_TARGET_LIST(X) X(AArch64) X(X86) X(WebAssembly)

// runtime/llvm_bridge.cpp: what LLVM-C cannot say, behind C entry points. It needs
// LLVM's C++ API linked into the compiler, which macOS and Linux have (static
// LLVM) and Windows does not yet (LLVM-C.dll exports the C API only), so Windows
// keeps the C path until it links LLVM statically too (docs/LLVM_BRIDGE_PLAN.md,
// step 2).
#ifndef _WIN32
#define PRISMIO_LLVM_BRIDGE 1
#ifdef __cplusplus
extern "C" {
#endif
// Materialises one function of a lazily loaded module. 0 on success; otherwise
// `*error`, when given, is a malloc'd message.
int prismio_llvm_materialize(LLVMValueRef function, char** error);
int prismio_llvm_section_name_valid(const char* triple, const char* name);
// Turns a function of a lazily loaded module into a declaration, unread.
void prismio_llvm_drop_body(LLVMValueRef function);
// Replace an alias with a declaration of the same name, for a codegen partition
// that does not emit the function it names.
void prismio_llvm_alias_to_declaration(LLVMValueRef alias);
// Prismio's passes inside LLVM's pipeline (llvm_bridge.cpp), one bit each.
// HOT_LOOP_UNROLL: hot innermost loops LoopVectorize left alone unroll partially.
#define PRISMIO_POLICY_HOT_LOOP_UNROLL 1
// COVERED_FILLS: a zero-fill of a frame array a loop nest then writes whole is deleted.
#define PRISMIO_POLICY_COVERED_FILLS 2
// SELF_RECURSION_UNFOLD: a small pure tree-recursive function is inlined into itself once.
#define PRISMIO_POLICY_SELF_RECURSION_UNFOLD 4
/* The header of a `Vec` that stays in its function, kept in registers. */
#define PRISMIO_POLICY_LIST_HEADERS 8
/* NARROW_COMPARES: a signed compare of two widened counters is made on their existing truncations. */
#define PRISMIO_POLICY_NARROW_COMPARES 16
// `<prefix>,default<O<level>>` (half 0), or one half of it: 1 = through the
// inliner's simplification, 2 = the per-function optimisation pipeline after it.
// `policies` adds the passes above. See llvm_bridge.cpp. 0 on success.
int prismio_llvm_run_default_half(LLVMModuleRef module, LLVMTargetMachineRef machine,
                                  const char* prefix, int level, int half,
                                  int unroll, int interleave, int vectorize_loops,
                                  int vectorize_slp, int policies, char** error);
// LLVMLinkModules2 with Linker::LinkOnlyNeeded: only the definitions `dst`
// declares, and what they reach, are linked. Consumes `src`. 0 on success.
int prismio_llvm_link_only_needed(LLVMModuleRef dst, LLVMModuleRef src);

// `module` as bitcode with its use-list order kept, which is how clang writes a module and
// which LLVM-C cannot ask for. The caller disposes the buffer.
LLVMMemoryBufferRef prismio_llvm_write_bitcode(LLVMModuleRef module);
#ifdef __cplusplus
}
#endif
#endif

#else

#include <stddef.h> // size_t
#include <stdint.h> // uint64_t

#ifdef __cplusplus
extern "C" {
#endif

typedef struct LLVMOpaqueContext *LLVMContextRef;
typedef struct LLVMOpaqueModule *LLVMModuleRef;
typedef struct LLVMOpaqueType *LLVMTypeRef;
typedef struct LLVMOpaqueValue *LLVMValueRef;
typedef struct LLVMOpaqueBasicBlock *LLVMBasicBlockRef;
typedef struct LLVMOpaqueBuilder *LLVMBuilderRef;
typedef struct LLVMOpaqueMetadata *LLVMMetadataRef;
typedef struct LLVMOpaqueOperandBundle *LLVMOperandBundleRef;

typedef int LLVMBool;

// LLVMIntPredicate
#define LLVMIntEQ 32
#define LLVMIntNE 33
#define LLVMIntUGT 34
#define LLVMIntUGE 35
#define LLVMIntULT 36
#define LLVMIntULE 37
#define LLVMIntSGT 38
#define LLVMIntSGE 39
#define LLVMIntSLT 40
#define LLVMIntSLE 41

// LLVMRealPredicate
#define LLVMRealOEQ 1
#define LLVMRealOGT 2
#define LLVMRealOGE 3
#define LLVMRealOLT 4
#define LLVMRealOLE 5
#define LLVMRealONE 6
#define LLVMRealUNE 14

// LLVMVerifierFailureAction
#define LLVMAbortProcessAction 0
#define LLVMPrintMessageAction 1
#define LLVMReturnStatusAction 2

// LLVMLinkage
#define LLVMExternalLinkage 0
#define LLVMInternalLinkage 8
#define LLVMPrivateLinkage 9

// --- context / module / builder -------------------------------------------
LLVMContextRef LLVMContextCreate(void);
void LLVMContextDispose(LLVMContextRef C);
LLVMModuleRef LLVMModuleCreateWithNameInContext(const char *ModuleID, LLVMContextRef C);
void LLVMDisposeModule(LLVMModuleRef M);
void LLVMSetTarget(LLVMModuleRef M, const char *Triple);
void LLVMSetDataLayout(LLVMModuleRef M, const char *DataLayoutStr);
void LLVMSetSourceFileName(LLVMModuleRef M, const char *Name, size_t Len);
LLVMBuilderRef LLVMCreateBuilderInContext(LLVMContextRef C);
void LLVMDisposeBuilder(LLVMBuilderRef Builder);

// --- types ------------------------------------------------------------------
LLVMTypeRef LLVMVoidTypeInContext(LLVMContextRef C);
LLVMTypeRef LLVMInt1TypeInContext(LLVMContextRef C);
LLVMTypeRef LLVMInt8TypeInContext(LLVMContextRef C);
LLVMTypeRef LLVMInt16TypeInContext(LLVMContextRef C);
LLVMTypeRef LLVMInt32TypeInContext(LLVMContextRef C);
LLVMTypeRef LLVMInt64TypeInContext(LLVMContextRef C);
LLVMTypeRef LLVMInt128TypeInContext(LLVMContextRef C);
LLVMTypeRef LLVMDoubleTypeInContext(LLVMContextRef C);
LLVMTypeRef LLVMPointerTypeInContext(LLVMContextRef C, unsigned AddressSpace);
LLVMTypeRef LLVMArrayType2(LLVMTypeRef ElementType, uint64_t ElementCount);
LLVMValueRef LLVMConstArray2(LLVMTypeRef ElementTy, LLVMValueRef *ConstantVals,
                             uint64_t Length);
LLVMTypeRef LLVMFunctionType(LLVMTypeRef ReturnType, LLVMTypeRef *ParamTypes,
                             unsigned ParamCount, LLVMBool IsVarArg);
LLVMTypeRef LLVMStructCreateNamed(LLVMContextRef C, const char *Name);
void LLVMStructSetBody(LLVMTypeRef StructTy, LLVMTypeRef *ElementTypes,
                       unsigned ElementCount, LLVMBool Packed);
LLVMTypeRef LLVMTypeOf(LLVMValueRef Val);

// --- constants --------------------------------------------------------------
LLVMValueRef LLVMConstInt(LLVMTypeRef IntTy, unsigned long long N, LLVMBool SignExtend);
LLVMValueRef LLVMConstReal(LLVMTypeRef RealTy, double N);
LLVMValueRef LLVMConstNull(LLVMTypeRef Ty);
LLVMValueRef LLVMConstPointerNull(LLVMTypeRef Ty);
LLVMValueRef LLVMConstStringInContext(LLVMContextRef C, const char *Str,
                                      unsigned Length, LLVMBool DontNullTerminate);
LLVMValueRef LLVMSizeOf(LLVMTypeRef Ty);

// --- functions / globals ----------------------------------------------------
LLVMValueRef LLVMAddFunction(LLVMModuleRef M, const char *Name, LLVMTypeRef FunctionTy);
LLVMValueRef LLVMGetNamedFunction(LLVMModuleRef M, const char *Name);
LLVMValueRef LLVMGetParam(LLVMValueRef Fn, unsigned Index);
LLVMTypeRef LLVMGlobalGetValueType(LLVMValueRef Global);
LLVMValueRef LLVMAddGlobal(LLVMModuleRef M, LLVMTypeRef Ty, const char *Name);
LLVMValueRef LLVMGetNamedGlobal(LLVMModuleRef M, const char *Name);
void LLVMSetInitializer(LLVMValueRef GlobalVar, LLVMValueRef ConstantVal);
void LLVMSetGlobalConstant(LLVMValueRef GlobalVar, LLVMBool IsConstant);
void LLVMSetLinkage(LLVMValueRef Global, int Linkage);
void LLVMSetUnnamedAddr(LLVMValueRef Global, LLVMBool HasUnnamedAddr);

// Metadata used by DataView's physical-column alias contract. These are part
// of LLVM-C 22 just like the builder calls below; the fallback declarations
// keep packaged Windows toolchains equivalent to builds using real headers.
LLVMMetadataRef LLVMMDStringInContext2(LLVMContextRef C, const char *Str,
                                       size_t SLen);
LLVMMetadataRef LLVMMDNodeInContext2(LLVMContextRef C, LLVMMetadataRef *MDs,
                                     size_t Count);
LLVMValueRef LLVMMetadataAsValue(LLVMContextRef C, LLVMMetadataRef MD);
LLVMMetadataRef LLVMValueAsMetadata(LLVMValueRef Val);
unsigned LLVMGetMDKindIDInContext(LLVMContextRef C, const char *Name,
                                  unsigned SLen);
void LLVMSetMetadata(LLVMValueRef Val, unsigned KindID, LLVMValueRef Node);

// --- basic blocks -----------------------------------------------------------
LLVMBasicBlockRef LLVMAppendBasicBlockInContext(LLVMContextRef C, LLVMValueRef Fn,
                                                const char *Name);
void LLVMPositionBuilderAtEnd(LLVMBuilderRef Builder, LLVMBasicBlockRef Block);
void LLVMPositionBuilderBefore(LLVMBuilderRef Builder, LLVMValueRef Instr);
LLVMBasicBlockRef LLVMGetInsertBlock(LLVMBuilderRef Builder);
// The entry block's first instruction, which is where a scratch alloca has to go
// -- one built at the current insert point inside a loop grows the stack every
// iteration. See str_scratch_slot in llvm-api-backend.c.
LLVMValueRef LLVMGetFirstInstruction(LLVMBasicBlockRef BB);
// Navigating to a value's definition, for code that has to be placed there
// rather than where it is first needed -- see str_data_ptr in
// llvm-api-backend.c, which canonicalises a String once per pair and must
// dominate every later use of it. The `IsA` pair are real exported symbols; the
// real headers generate them from LLVM_FOR_EACH_VALUE_SUBCLASS, and both return
// the value itself or NULL.
LLVMValueRef LLVMIsAInstruction(LLVMValueRef Val);
LLVMValueRef LLVMIsAPHINode(LLVMValueRef Val);
LLVMValueRef LLVMGetNextInstruction(LLVMValueRef Inst);
LLVMBasicBlockRef LLVMGetInstructionParent(LLVMValueRef Inst);
LLVMValueRef LLVMGetBasicBlockTerminator(LLVMBasicBlockRef BB);
LLVMValueRef LLVMGetBasicBlockParent(LLVMBasicBlockRef BB);
// A switch case's value (ir_switch_case_value), and the operand walk
// is_elem_size_load already did without a declaration here.
LLVMValueRef LLVMIsAConstantInt(LLVMValueRef Val);
long long LLVMConstIntGetSExtValue(LLVMValueRef ConstantVal);
LLVMValueRef LLVMGetOperand(LLVMValueRef Val, unsigned Index);
int LLVMGetNumOperands(LLVMValueRef Val);

// --- instructions -----------------------------------------------------------
LLVMValueRef LLVMBuildAdd(LLVMBuilderRef, LLVMValueRef, LLVMValueRef, const char *Name);
LLVMValueRef LLVMBuildSub(LLVMBuilderRef, LLVMValueRef, LLVMValueRef, const char *Name);
LLVMValueRef LLVMBuildNSWAdd(LLVMBuilderRef, LLVMValueRef, LLVMValueRef, const char *Name);
LLVMValueRef LLVMBuildNSWSub(LLVMBuilderRef, LLVMValueRef, LLVMValueRef, const char *Name);
LLVMValueRef LLVMBuildMul(LLVMBuilderRef, LLVMValueRef, LLVMValueRef, const char *Name);
LLVMValueRef LLVMBuildSDiv(LLVMBuilderRef, LLVMValueRef, LLVMValueRef, const char *Name);
LLVMValueRef LLVMBuildUDiv(LLVMBuilderRef, LLVMValueRef, LLVMValueRef, const char *Name);
LLVMValueRef LLVMBuildSRem(LLVMBuilderRef, LLVMValueRef, LLVMValueRef, const char *Name);
LLVMValueRef LLVMBuildURem(LLVMBuilderRef, LLVMValueRef, LLVMValueRef, const char *Name);
LLVMValueRef LLVMBuildFAdd(LLVMBuilderRef, LLVMValueRef, LLVMValueRef, const char *Name);
LLVMValueRef LLVMBuildFSub(LLVMBuilderRef, LLVMValueRef, LLVMValueRef, const char *Name);
LLVMValueRef LLVMBuildFMul(LLVMBuilderRef, LLVMValueRef, LLVMValueRef, const char *Name);
LLVMValueRef LLVMBuildFDiv(LLVMBuilderRef, LLVMValueRef, LLVMValueRef, const char *Name);
LLVMValueRef LLVMBuildFRem(LLVMBuilderRef, LLVMValueRef, LLVMValueRef, const char *Name);
void LLVMSetFastMathFlags(LLVMValueRef FPMathInst, unsigned FMF);
LLVMValueRef LLVMBuildAnd(LLVMBuilderRef, LLVMValueRef, LLVMValueRef, const char *Name);
LLVMValueRef LLVMBuildOr(LLVMBuilderRef, LLVMValueRef, LLVMValueRef, const char *Name);
LLVMValueRef LLVMBuildXor(LLVMBuilderRef, LLVMValueRef, LLVMValueRef, const char *Name);
LLVMValueRef LLVMBuildShl(LLVMBuilderRef, LLVMValueRef, LLVMValueRef, const char *Name);
LLVMValueRef LLVMBuildLShr(LLVMBuilderRef, LLVMValueRef, LLVMValueRef, const char *Name);
LLVMValueRef LLVMBuildAShr(LLVMBuilderRef, LLVMValueRef, LLVMValueRef, const char *Name);
LLVMValueRef LLVMBuildNeg(LLVMBuilderRef, LLVMValueRef, const char *Name);
LLVMValueRef LLVMBuildFNeg(LLVMBuilderRef, LLVMValueRef, const char *Name);
LLVMValueRef LLVMBuildNot(LLVMBuilderRef, LLVMValueRef, const char *Name);
LLVMValueRef LLVMBuildICmp(LLVMBuilderRef, int Op, LLVMValueRef LHS, LLVMValueRef RHS,
                           const char *Name);
LLVMValueRef LLVMBuildFCmp(LLVMBuilderRef, int Op, LLVMValueRef LHS, LLVMValueRef RHS,
                           const char *Name);
LLVMValueRef LLVMBuildAlloca(LLVMBuilderRef, LLVMTypeRef Ty, const char *Name);
LLVMValueRef LLVMBuildArrayAlloca(LLVMBuilderRef, LLVMTypeRef Ty, LLVMValueRef Val,
                                  const char *Name);
LLVMValueRef LLVMBuildLoad2(LLVMBuilderRef, LLVMTypeRef Ty, LLVMValueRef PointerVal,
                            const char *Name);
LLVMValueRef LLVMBuildStore(LLVMBuilderRef, LLVMValueRef Val, LLVMValueRef Ptr);

// First-class aggregates, for the fat `String` -- see the note over `ir_undef`
// in llvm-api-backend.c. Declared here as well as used there because this header
// is the LLVM C API as the *packaging* build sees it: `tools/package.sh` compiles
// the backend without -DPRISMIO_LLVM_REAL_HEADERS, so anything missing from this
// shim is an implicit declaration and a hard error there while the bootstrap,
// which does use the real headers, builds cleanly. That asymmetry is why the
// test suite packages a toolchain rather than trusting a successful bootstrap.
// Type introspection, for the fat-String coercion in `coerce_for`. The enum is
// spelled out rather than included: this header is the LLVM C API as the
// *packaging* build sees it, and it deliberately declares only what the backend
// uses. The enum is append-only, so the ordinals are stable: Integer 8, Struct
// 10, Array 11, Pointer 12, Vector 13 in llvm-c/Core.h.
//
// **Struct was written here as 5, which is FP128.** Every struct-kind test in a
// backend built against this header -- the packaged backend.a -- was false,
// including coerce_for's fat-String case. Found 2026-09-24 while adding the
// array and vector kinds below, by reading the values off the pinned Core.h
// rather than from this comment.
typedef enum { PRISMIO_LLVM_STRUCT_TYPE_KIND = 10 } PrismioLLVMTypeKindProbe;
#define LLVMStructTypeKind PRISMIO_LLVM_STRUCT_TYPE_KIND
#define LLVMArrayTypeKind 11
#define LLVMPointerTypeKind 12
#define LLVMVectorTypeKind 13
// LLVMIntegerTypeKind is 8, from the same append-only enum and stable for the
// same reason. Read by the checked-arithmetic path, which is overloaded on the
// integer width and must refuse anything that has none.
#define LLVMIntegerTypeKind 8
int LLVMGetTypeKind(LLVMTypeRef Ty);
unsigned LLVMGetIntTypeWidth(LLVMTypeRef IntegerTy);
const char *LLVMGetStructName(LLVMTypeRef Ty);

// The anonymous struct the overflow intrinsics return -- `{iN, i1}`. Distinct
// from LLVMStructTypeInContext's named sibling used for nominal types: this one
// is structural, which is what the intrinsic signature wants.
LLVMTypeRef LLVMStructTypeInContext(LLVMContextRef C, LLVMTypeRef *ElementTypes,
                                    unsigned ElementCount, LLVMBool Packed);

LLVMValueRef LLVMGetUndef(LLVMTypeRef Ty);
LLVMBool LLVMIsConstant(LLVMValueRef Val);
LLVMValueRef LLVMGetAggregateElement(LLVMValueRef C, unsigned Idx);
LLVMValueRef LLVMBuildInsertValue(LLVMBuilderRef, LLVMValueRef AggVal,
                                  LLVMValueRef EltVal, unsigned Index,
                                  const char *Name);
LLVMValueRef LLVMBuildExtractValue(LLVMBuilderRef, LLVMValueRef AggVal,
                                   unsigned Index, const char *Name);
LLVMValueRef LLVMConstNamedStruct(LLVMTypeRef StructTy,
                                  LLVMValueRef *ConstantVals, unsigned Count);
// Writing an inline struct field copies bytes rather than storing an address.
//
// The alignment has to be the one LLVM actually placed the field at, not a
// convenient 8: a nested struct of three i32 has ABI alignment 4, so the second
// of two lands at offset 12, and promising 8 there licenses an aligned move that
// faults. LLVMABIAlignmentOfType is the same number LLVMStructSetBody used.
LLVMValueRef LLVMBuildMemCpy(LLVMBuilderRef, LLVMValueRef Dst, unsigned DstAlign,
                             LLVMValueRef Src, unsigned SrcAlign, LLVMValueRef Size);
// SPEC 5.1's `unique` on a parameter, lowered as the aliasing fact it already
// asserts. Parameter indices are 1-based; 0 is the return value.
typedef struct LLVMOpaqueAttributeRef *LLVMAttributeRef;
unsigned LLVMGetEnumAttributeKindForName(const char *Name, size_t SLen);
LLVMAttributeRef LLVMCreateEnumAttribute(LLVMContextRef, unsigned KindID, unsigned long long Val);
LLVMAttributeRef LLVMCreateStringAttribute(LLVMContextRef C, const char *K, unsigned KLength,
                                           const char *V, unsigned VLength);
void LLVMAddAttributeAtIndex(LLVMValueRef F, unsigned Idx, LLVMAttributeRef A);
// -Os and -Oz mark every defined function (mark_functions_for_size).
enum { LLVMAttributeFunctionIndex = ~0U };
LLVMContextRef LLVMGetModuleContext(LLVMModuleRef M);
LLVMValueRef LLVMGetFirstFunction(LLVMModuleRef M);
LLVMValueRef LLVMGetNextFunction(LLVMValueRef Fn);
unsigned LLVMCountBasicBlocks(LLVMValueRef Fn);
void LLVMDisposeErrorMessage(char *ErrMsg);
// Attributes on one call rather than on the callee. A foreign function's
// contract is written at its `extern fn` declaration in Prismio, and the place
// codegen can act on it is the call it is emitting -- see ir_call_arg_borrow.
void LLVMAddCallSiteAttribute(LLVMValueRef C, unsigned Idx, LLVMAttributeRef A);
// Memory access with an ordering, atomic read-modify-write, a fence, and inline
// assembly: what the `__builtin_mem_*` and `__builtin_asm*` builtins lower to
// (src/common/mem_builtins.psm). The enum values are LLVM's, stable since the
// C API gained them.
//
// LLVMAtomicOrdering
#define LLVMAtomicOrderingNotAtomic 0
#define LLVMAtomicOrderingSequentiallyConsistent 7
// LLVMAtomicRMWBinOp
#define LLVMAtomicRMWBinOpXchg 0
#define LLVMAtomicRMWBinOpAdd 1
#define LLVMAtomicRMWBinOpSub 2
#define LLVMAtomicRMWBinOpAnd 3
#define LLVMAtomicRMWBinOpOr 5
#define LLVMAtomicRMWBinOpXor 6
// LLVMInlineAsmDialect
#define LLVMInlineAsmDialectATT 0
const char *LLVMGetValueName(LLVMValueRef Val);
void LLVMSetSection(LLVMValueRef Global, const char *Section);
LLVMValueRef LLVMAddAlias2(LLVMModuleRef M, LLVMTypeRef ValueTy, unsigned AddrSpace,
                           LLVMValueRef Aliasee, const char *Name);
void LLVMSetVolatile(LLVMValueRef MemoryAccessInst, LLVMBool IsVolatile);
void LLVMSetOrdering(LLVMValueRef MemoryAccessInst, int Ordering);
void LLVMSetAlignment(LLVMValueRef V, unsigned Bytes);
LLVMValueRef LLVMBuildAtomicRMW(LLVMBuilderRef, int Op, LLVMValueRef Ptr,
                                LLVMValueRef Val, int Ordering, LLVMBool SingleThread);
LLVMValueRef LLVMBuildAtomicCmpXchg(LLVMBuilderRef, LLVMValueRef Ptr, LLVMValueRef Cmp,
                                    LLVMValueRef New, int SuccessOrdering,
                                    int FailureOrdering, LLVMBool SingleThread);
LLVMValueRef LLVMBuildFence(LLVMBuilderRef, int Ordering, LLVMBool SingleThread,
                            const char *Name);
LLVMValueRef LLVMGetInlineAsm(LLVMTypeRef Ty, const char *AsmString, size_t AsmStringSize,
                              const char *Constraints, size_t ConstraintsSize,
                              LLVMBool HasSideEffects, LLVMBool IsAlignStack,
                              int Dialect, LLVMBool CanThrow);
typedef struct LLVMOpaqueTargetData *LLVMTargetDataRef;
LLVMTargetDataRef LLVMGetModuleDataLayout(LLVMModuleRef M);
unsigned LLVMABIAlignmentOfType(LLVMTargetDataRef, LLVMTypeRef Ty);
// M4.2. The bytes one element of an inline container occupies, which is the
// number the container is stamped with at construction. Read from the module's
// data layout, so a --target build sizes for the target.
unsigned long long LLVMABISizeOfType(LLVMTargetDataRef, LLVMTypeRef Ty);
// LAYOUT 6's hot/cold split. A T3 object's cold block is reached from the
// *runtime*, which has only a pointer and a byte offset -- so rc_alloc's spare
// header word is told where in the hot record the link sits, and that number is
// the one LLVM placed it at rather than a recomputed guess. Same reason
// LLVMABIAlignmentOfType is read back above.
unsigned long long LLVMOffsetOfElement(LLVMTargetDataRef, LLVMTypeRef StructTy,
                                       unsigned Element);
LLVMValueRef LLVMBuildGEP2(LLVMBuilderRef, LLVMTypeRef Ty, LLVMValueRef Pointer,
                           LLVMValueRef *Indices, unsigned NumIndices, const char *Name);
LLVMValueRef LLVMBuildInBoundsGEP2(LLVMBuilderRef, LLVMTypeRef Ty, LLVMValueRef Pointer,
                                   LLVMValueRef *Indices, unsigned NumIndices,
                                   const char *Name);
LLVMValueRef LLVMBuildStructGEP2(LLVMBuilderRef, LLVMTypeRef Ty, LLVMValueRef Pointer,
                                 unsigned Idx, const char *Name);
LLVMValueRef LLVMBuildCall2(LLVMBuilderRef, LLVMTypeRef, LLVMValueRef Fn,
                            LLVMValueRef *Args, unsigned NumArgs, const char *Name);
LLVMOperandBundleRef LLVMCreateOperandBundle(const char *Tag, size_t TagLen,
                                             LLVMValueRef *Args, unsigned NumArgs);
void LLVMDisposeOperandBundle(LLVMOperandBundleRef Bundle);
LLVMValueRef LLVMBuildCallWithOperandBundles(LLVMBuilderRef, LLVMTypeRef, LLVMValueRef Fn,
                                             LLVMValueRef *Args, unsigned NumArgs,
                                             LLVMOperandBundleRef *Bundles,
                                             unsigned NumBundles, const char *Name);
LLVMValueRef LLVMBuildRet(LLVMBuilderRef, LLVMValueRef V);
LLVMValueRef LLVMBuildRetVoid(LLVMBuilderRef);
LLVMValueRef LLVMBuildBr(LLVMBuilderRef, LLVMBasicBlockRef Dest);
LLVMValueRef LLVMBuildCondBr(LLVMBuilderRef, LLVMValueRef If, LLVMBasicBlockRef Then,
                             LLVMBasicBlockRef Else);
LLVMValueRef LLVMBuildSwitch(LLVMBuilderRef, LLVMValueRef V,
                             LLVMBasicBlockRef Else, unsigned NumCases);
void LLVMAddCase(LLVMValueRef Switch, LLVMValueRef OnVal,
                 LLVMBasicBlockRef Dest);
LLVMValueRef LLVMBuildUnreachable(LLVMBuilderRef);
// The flat-`List` element views' merges. The pointer form uses `select` between
// an in-range address and null; both pointer and scalar forms use `phi` to join
// checked/representation arms. These are the only phis codegen builds, because
// every other merge in this backend is a store to an alloca mem2reg promotes.
LLVMValueRef LLVMBuildSelect(LLVMBuilderRef, LLVMValueRef If, LLVMValueRef Then,
                             LLVMValueRef Else, const char *Name);
LLVMValueRef LLVMBuildPhi(LLVMBuilderRef, LLVMTypeRef Ty, const char *Name);
void LLVMAddIncoming(LLVMValueRef PhiNode, LLVMValueRef *IncomingValues,
                     LLVMBasicBlockRef *IncomingBlocks, unsigned Count);
LLVMValueRef LLVMBuildZExt(LLVMBuilderRef, LLVMValueRef Val, LLVMTypeRef DestTy,
                           const char *Name);
LLVMValueRef LLVMBuildSExt(LLVMBuilderRef, LLVMValueRef Val, LLVMTypeRef DestTy,
                           const char *Name);
LLVMValueRef LLVMBuildTrunc(LLVMBuilderRef, LLVMValueRef Val, LLVMTypeRef DestTy,
                            const char *Name);
LLVMValueRef LLVMBuildPtrToInt(LLVMBuilderRef, LLVMValueRef Val, LLVMTypeRef DestTy,
                               const char *Name);
LLVMValueRef LLVMBuildIntToPtr(LLVMBuilderRef, LLVMValueRef Val, LLVMTypeRef DestTy,
                               const char *Name);
LLVMValueRef LLVMBuildBitCast(LLVMBuilderRef, LLVMValueRef Val, LLVMTypeRef DestTy,
                              const char *Name);
LLVMValueRef LLVMBuildSIToFP(LLVMBuilderRef, LLVMValueRef Val, LLVMTypeRef DestTy,
                             const char *Name);
LLVMValueRef LLVMBuildUIToFP(LLVMBuilderRef, LLVMValueRef Val, LLVMTypeRef DestTy,
                             const char *Name);
LLVMValueRef LLVMBuildFPToSI(LLVMBuilderRef, LLVMValueRef Val, LLVMTypeRef DestTy,
                             const char *Name);
LLVMValueRef LLVMBuildFPToUI(LLVMBuilderRef, LLVMValueRef Val, LLVMTypeRef DestTy,
                             const char *Name);
LLVMValueRef LLVMBuildGlobalStringPtr(LLVMBuilderRef, const char *Str, const char *Name);

// --- output / diagnostics ---------------------------------------------------
LLVMBool LLVMVerifyModule(LLVMModuleRef M, int Action, char **OutMessage);

// Merging the curated inlinable module into the program's (M1.1). One function,
// with a plain shape -- two opaque module handles and an int result -- which is
// why it is transcribable here where LLJIT and DIBuilder are not. It *consumes*
// Src whether it succeeds or fails; ir_link_modules is written around that.
LLVMBool LLVMLinkModules2(LLVMModuleRef Dest, LLVMModuleRef Src);
LLVMBool LLVMPrintModuleToFile(LLVMModuleRef M, const char *Filename, char **ErrorMessage);
char *LLVMPrintModuleToString(LLVMModuleRef M);
void LLVMDisposeMessage(char *Message);
void LLVMGetVersion(unsigned *Major, unsigned *Minor, unsigned *Patch);

// --- optimization (new pass manager) ----------------------------------------
typedef struct LLVMOpaqueError *LLVMErrorRef;
typedef struct LLVMOpaqueTargetMachine *LLVMTargetMachineRef;
typedef struct LLVMOpaquePassBuilderOptions *LLVMPassBuilderOptionsRef;

LLVMPassBuilderOptionsRef LLVMCreatePassBuilderOptions(void);
void LLVMDisposePassBuilderOptions(LLVMPassBuilderOptionsRef Options);
LLVMErrorRef LLVMRunPasses(LLVMModuleRef M, const char *Passes,
                           LLVMTargetMachineRef TM, LLVMPassBuilderOptionsRef Options);
char *LLVMGetErrorMessage(LLVMErrorRef Err);

#ifdef __cplusplus
}
#endif

#endif // PRISMIO_LLVM_REAL_HEADERS

#endif // PRISMIO_LLVM_H
