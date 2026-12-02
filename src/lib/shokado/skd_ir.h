#ifndef SKD_IR_H
#define SKD_IR_H

#include "skd_common.h"
#include "skd_arena.h"
#include "skd_table.h"
#include "skd_type.h"
#include "skd_const.h"

SKD_EXTERN_C_BEGIN

typedef struct SKDStream         SKDStream;
typedef struct SKDType           SKDType;
typedef struct SKDEvalOptions    SKDEvalOptions;
typedef struct SKDIRFunction     SKDIRFunction;
typedef struct SKDIRBinding      SKDIRBinding;
typedef struct SKDIRBindCounts   SKDIRBindCounts;
typedef struct SKDIRCallee       SKDIRCallee;
typedef struct SKDIRGlobal       SKDIRGlobal;
typedef struct SKDIRSymbol       SKDIRSymbol;
typedef struct SKDIRSymbolTable  SKDIRSymbolTable;
typedef struct SKDIRFeature      SKDIRFeature;
typedef struct SKDIRBlock        SKDIRBlock;
typedef struct SKDIRInst         SKDIRInst;
typedef struct SKDIRSlot         SKDIRSlot;
typedef struct SKDIRValueInfo    SKDIRValueInfo;
typedef struct SKDIRLiteral      SKDIRLiteral;
typedef struct SKDIROperand      SKDIROperand;
typedef struct SKDIRAlias        SKDIRAlias;
typedef struct SKDIRFile         SKDIRFile;
typedef struct SKDIREdit         SKDIREdit;
typedef struct SKDIREditor       SKDIREditor;
typedef struct SKDIRModule       SKDIRModule;
typedef struct SKDIRFrame        SKDIRFrame;
typedef struct SKDIRBuilder      SKDIRBuilder;
typedef struct SKDIRInsertion    SKDIRInsertion;
typedef struct SKDIRCopy         SKDIRCopy;
typedef SKDLanes                 SKDIRImms;

typedef SKDSlice(SKDIRSlot)                SKDIRInsts;
typedef SKDSlice(SKDIRBlock*)              SKDIRBlocks;
typedef SKDSlice(SKDIRValueInfo)           SKDIRValueInfos;
typedef SKDSlice(SKDIRBinding)             SKDIRBindings;
typedef SKDSlice(SKDIRFunction*)           SKDIRFunctions;
typedef SKDSlice(SKDString)                SKDIRNames;
typedef SKDSlice(SKDIRFile)                SKDIRFiles;
typedef SKDSlice(SKDIRAlias)               SKDIRAliases;
typedef SKDSlice(SKDIRCallee)              SKDIRCallees;
typedef SKDSlice(SKDIRGlobal*)             SKDIRGlobals;
typedef SKDSlice(const SKDIRModule* const) SKDIRModules;

typedef SKDBool (*SKDIRVisit)(void* udata, SKDIRInst* inst);
typedef SKDDiagnostic (*SKDIRLocate)(const void* udata, SKDLocation at);

enum SKDIROpcode {
#define SKD(name, ...) SKD_IR_##name,
#include "tab/ir_opcode.inl"
	SKD_IR_OPCODE_COUNT
};
typedef enum SKDIROpcode SKDIROpcode;

enum SKDIRIntrinsic {
#define SKD(name, ...) SKD_IR_INTRINSIC_##name,
#include "tab/intrinsic.inl"
	SKD_IR_INTRINSIC_COUNT
};
typedef enum SKDIRIntrinsic SKDIRIntrinsic;

enum SKDIREffect {
	SKD_IR_EFFECT_PURE       = 0,
	SKD_IR_EFFECT_CONVERGENT = 1u << 0,
	SKD_IR_EFFECT_IMPURE     = 1u << 1,
	SKD_IR_EFFECT_DERIVATIVE = 1u << 2,
	SKD_IR_EFFECT_READS      = 1u << 3
};
typedef enum SKDIREffect SKDIREffect;

enum SKDIRPhase {
	SKD_IR_PHASE_REAL,
	SKD_IR_PHASE_CONST,
	SKD_IR_PHASE_VIRT
};
typedef enum SKDIRPhase SKDIRPhase;

enum SKDIRDemand {
	SKD_IR_DEMAND_ALL,     // every bit of every operand
	SKD_IR_DEMAND_PASS,    // the bits read from the result
	SKD_IR_DEMAND_SELECT,  // the condition whole, the bits read from the result of either arm
	SKD_IR_DEMAND_INDEX,   // the index whole, the bits read from the result of the rest
	SKD_IR_DEMAND_BAND,
	SKD_IR_DEMAND_BOR,
	SKD_IR_DEMAND_BXOR,
	SKD_IR_DEMAND_LOW,     // every bit up to the highest read from the result
	SKD_IR_DEMAND_IMUL,
	SKD_IR_DEMAND_ISHL,
	SKD_IR_DEMAND_USHR,
	SKD_IR_DEMAND_ISHR,
	SKD_IR_DEMAND_IROTATE,
	SKD_IR_DEMAND_BREV,
	SKD_IR_DEMAND_BFI,
	SKD_IR_DEMAND_IBFE,
	SKD_IR_DEMAND_UBFE,
	SKD_IR_DEMAND_ILT,     // ilt and igeq against a literal bound
	SKD_IR_DEMAND_ILEQ,    // ileq and igt against a literal bound less 1
	SKD_IR_DEMAND_ULT,     // ult and ugeq against a literal bound
	SKD_IR_DEMAND_ULEQ,    // uleq and ugt against a literal bound less 1
	SKD_IR_DEMAND_BITCAST,
	SKD_IR_DEMAND_CONVERT,
	SKD_IR_DEMAND_CANON    // the bits read from the result when all are exponent bits, or every bit
};
typedef enum SKDIRDemand SKDIRDemand;

enum {
	SKD_IR_VERIFY_BOOL    = 1u << SKD_SCALAR_KIND_BOOL,
	SKD_IR_VERIFY_SINT    = 1u << SKD_SCALAR_KIND_SINT,
	SKD_IR_VERIFY_UINT    = 1u << SKD_SCALAR_KIND_UINT,
	SKD_IR_VERIFY_INT     = SKD_IR_VERIFY_SINT | SKD_IR_VERIFY_UINT,
	SKD_IR_VERIFY_FLOAT   = 1u << SKD_SCALAR_KIND_FLOAT,
	SKD_IR_VERIFY_NUMBER  = SKD_IR_VERIFY_INT | SKD_IR_VERIFY_FLOAT,
	SKD_IR_VERIFY_BITWISE = SKD_IR_VERIFY_INT | SKD_IR_VERIFY_BOOL,
	SKD_IR_VERIFY_ANY     = 0xf
};

enum SKDIRTypes {
	SKD_IR_TYPES_SAME    = 1u << 0,
	SKD_IR_TYPES_SPLAT   = 1u << 1,
	SKD_IR_TYPES_MATRIX  = 1u << 2,
	SKD_IR_TYPES_W32     = 1u << 3,
	SKD_IR_TYPES_COMPARE = 1u << 4
};

typedef struct SKDIROpcodeRow SKDIROpcodeRow;

struct SKDIROpcodeRow {
	SKDString   name;
	SKDBool     commutes;
	SKDUint8    effect;
	SKDOperator op;
	SKDUint8    pick;
	SKDUint8    results;
	SKDUint8    least;
	SKDUint8    most;
	SKDUint8    types;
	SKDUint8    kinds;
	SKDUint8    at;
	SKDUint8    phase;
	SKDUint8    demand;
	SKDUint16   dense;
	SKDUint16   plain;
	SKDUint8    scope;
	SKDUint8    stages;
};

SKD_API extern const SKDIROpcodeRow SKD_IR_OPCODES[];
SKD_API extern const SKDString SKD_IR_STAGES[];
SKD_API extern const SKDString SKD_IR_INTERPOLATES[];

enum SKDIRFastBit {
#define SKD(name, ...) SKD_IR_FAST_BIT_##name,
#include "tab/ir_fast.inl"
	SKD_IR_FAST_COUNT
};
typedef enum SKDIRFastBit SKDIRFastBit;

enum SKDIRFast {
#define SKD(name, ...) SKD_IR_FAST_##name = 1 << SKD_IR_FAST_BIT_##name,
#include "tab/ir_fast.inl"
	SKD_IR_FAST_NONE = 0
};
typedef enum SKDIRFast SKDIRFast;

#define SKD_IR_FAST_TRANSFORMS \
	(SKD_IR_FAST_ALLOWREASSOC | SKD_IR_FAST_ALLOWCONTRACT | SKD_IR_FAST_ALLOWTRANSFORM)

enum SKDIRSample {
	SKD_IR_SAMPLE_COMPARED = 1u << 0,
	SKD_IR_SAMPLE_FETCHED  = 1u << 1
};
typedef enum SKDIRSample SKDIRSample;

enum SKDIRRayFlag {
	SKD_IR_RAY_OPAQUE         = 0x1,
	SKD_IR_RAY_SKIP_TRIANGLES = 0x100,
	SKD_IR_RAY_SKIP_BOXES     = 0x200
};
typedef enum SKDIRRayFlag SKDIRRayFlag;

enum SKDIRCandidate {
	SKD_IR_CANDIDATE_TRIANGLE = 1,
	SKD_IR_CANDIDATE_BOX      = 2
};
typedef enum SKDIRCandidate SKDIRCandidate;

enum SKDIRStage {
#define SKD(name, ...) SKD_IR_STAGE_##name,
#include "tab/ir_stage.inl"
	SKD_IR_STAGE_COUNT
};
typedef enum SKDIRStage SKDIRStage;

enum SKDIRContext {
#define SKD(name, ...) SKD_IR_CONTEXT_##name,
#include "tab/ir_context.inl"
	SKD_IR_CONTEXT_COUNT
};
typedef enum SKDIRContext SKDIRContext;
SKD_STATIC_ASSERT(SKD_IR_CONTEXT_COUNT <= 32, SKDIRContext);

enum SKDIRBuiltin {
#define SKD(name, ...) SKD_IR_BUILTIN_##name,
#include "tab/ir_builtin.inl"
	SKD_IR_BUILTIN_COUNT
};
typedef enum SKDIRBuiltin SKDIRBuiltin;

#define SKD_IR_DISTANCE_LIMIT 8

enum SKDIRBind {
#define SKD(name, ...) SKD_IR_BIND_##name,
#include "tab/ir_bind.inl"
	SKD_IR_BIND_COUNT
};
typedef enum SKDIRBind SKDIRBind;

enum SKDIRSet {
	SKD_IR_SET_BUFFERS,
	SKD_IR_SET_TEXTURES,
	SKD_IR_SET_SAMPLERS,
	SKD_IR_SET_NONE
};
typedef enum SKDIRSet SKDIRSet;

enum SKDIRHandle {
	SKD_IR_HANDLE_NONE,
	SKD_IR_HANDLE_BOUND,
	SKD_IR_HANDLE_IMPLICIT,
	SKD_IR_HANDLE_EXPLICIT,
	SKD_IR_HANDLE_MIXED
};
typedef enum SKDIRHandle SKDIRHandle;

enum SKDIRInterpolate {
#define SKD(name, ...) SKD_IR_INTERPOLATE_##name,
#include "tab/ir_interpolate.inl"
	SKD_IR_INTERPOLATE_COUNT
};
typedef enum SKDIRInterpolate SKDIRInterpolate;

enum SKDIRScope {
#define SKD(name, ...) SKD_IR_SCOPE_##name,
#include "tab/ir_scope.inl"
};
typedef enum SKDIRScope SKDIRScope;

enum SKDIRSemantics {
	SKD_IR_SEMANTICS_ACQUIRE         = 0x2,
	SKD_IR_SEMANTICS_RELEASE         = 0x4,
	SKD_IR_SEMANTICS_ACQUIRE_RELEASE = 0x8,
	SKD_IR_SEMANTICS_STORAGE         = 0x40,
	SKD_IR_SEMANTICS_WORKGROUP       = 0x100,
	SKD_IR_SEMANTICS_IMAGE           = 0x800,
	SKD_IR_SEMANTICS_ACQUIRES        = 0xa,
	SKD_IR_SEMANTICS_RELEASES        = 0xc,
	SKD_IR_SEMANTICS_ORDERS          = 0xe,
	SKD_IR_SEMANTICS_MEMORY          = 0x940
};
typedef enum SKDIRSemantics SKDIRSemantics;

enum SKDIRScan {
	SKD_IR_SCAN_REDUCE,
	SKD_IR_SCAN_INCLUSIVE,
	SKD_IR_SCAN_EXCLUSIVE
};
typedef enum SKDIRScan SKDIRScan;

enum SKDIRDirection {
	SKD_IR_DIRECTION_HORIZONTAL,
	SKD_IR_DIRECTION_VERTICAL,
	SKD_IR_DIRECTION_DIAGONAL
};
typedef enum SKDIRDirection SKDIRDirection;

#define SKD_IR_CLUSTER_LIMIT 128

enum SKDIRMode {
	SKD_IR_MODE_EARLY_DEPTH   = 1u << 0,
	SKD_IR_MODE_DEPTH_GREATER = 1u << 1,
	SKD_IR_MODE_DEPTH_LESS    = 1u << 2
};
typedef enum SKDIRMode SKDIRMode;

enum SKDIRDepth {
#define SKD(name, ...) SKD_IR_DEPTH_##name,
#include "tab/ir_depth.inl"
	SKD_IR_DEPTH_COUNT
};
typedef enum SKDIRDepth SKDIRDepth;

enum SKDIRInline {
	SKD_IR_INLINE_AUTO,
	SKD_IR_INLINE_NEVER,
	SKD_IR_INLINE_ALWAYS
};
typedef enum SKDIRInline SKDIRInline;

enum SKDIRLinkage {
#define SKD(name, ...) SKD_IR_LINKAGE_##name,
#include "tab/ir_linkage.inl"
};
typedef enum SKDIRLinkage SKDIRLinkage;

enum SKDIRStorage {
#define SKD(name, ...) SKD_IR_STORAGE_##name,
#include "tab/ir_storage.inl"
};
typedef enum SKDIRStorage SKDIRStorage;

typedef SKDUint32 SKDIRValue;
typedef SKDSlice(SKDIRValue) SKDIRValues;
typedef const SKDType* (*SKDIRTypeOf)(const void* udata, SKDIRValue value);

#define SKD_IR_FILE_NONE     0xffffffffu
#define SKD_IR_TEMPLATE_NONE 0xffffffffu

// Maximum number of operands or results of one instruction.
#define SKD_IR_LIMIT  255
#define SKD_IR_PARAMS (SKD_IR_LIMIT - 2)

// Maximum number of samples of a multisampled image.
#define SKD_IR_SAMPLE_LIMIT 64

enum SKDIRImageOperand {
	SKD_IR_IMAGE_BIAS    = 0x01,
	SKD_IR_IMAGE_LEVEL   = 0x02,
	SKD_IR_IMAGE_GRAD    = 0x04,
	SKD_IR_IMAGE_OFFSET  = 0x08,
	SKD_IR_IMAGE_OFFSETS = 0x20,
	SKD_IR_IMAGE_CLAMP   = 0x80
};
typedef enum SKDIRImageOperand SKDIRImageOperand;

#define SKD_IR_OPCODE_MASK   0x7fffu
#define SKD_IR_LITERAL_SHIFT 15
#define SKD_IR_MORE          (1u << 19)
#define SKD_IR_MARKS         0xf8000u
#define SKD_IR_FLAGS_SHIFT   20
#define SKD_IR_FLAGS_MASK    0x7u
#define SKD_IR_WIDE          (1u << 23)
#define SKD_IR_COUNT_SHIFT   24

#define SKD_IR_VALUE_NONE  0
#define SKD_IR_VALUE_LIMIT 0x80000000u

// The first word of an instruction.
struct SKDIRInst {
	SKDUint32 word;
};

struct SKDIRSlot {
	SKDIRInst*  inst;
	SKDLocation location;
};

struct SKDIRBlock {
	SKDIRInsts insts;
	SKDUint32  continues; // count of continue edges, stored on the body of a loop
	SKDUint32  breaks;    // same as continues, for break edges
	SKDUint8   fast;
};

struct SKDIRValueInfo {
	const SKDType* type;
	SKDIRInst*     def;
};

struct SKDIRLiteral {
	const SKDType* type;
	SKDUint64      imm;
};

struct SKDIROperand {
	SKDUint32 word;
	SKDUint32 high;
	SKDBool   literal;
	SKDBool   wide;
};

SKD_API extern const SKDIROperand SKD_IR_NONE;

struct SKDIRBinding {
	SKDUint32 number;
	SKDUint8  kind;
	SKDUint8  interpolate;
	SKDUint8  index;
};

struct SKDIRBindCounts {
	SKDUint64 constants;
	SKDUint64 storage;
	SKDUint64 textures;
	SKDUint64 images;
	SKDUint64 samplers;
};

struct SKDIRCallee {
	SKDUint64      template_id;
	const SKDType* type;
};

enum SKDIRSymbolKind {
	SKD_IR_SYMBOL_FUNCTION,
	SKD_IR_SYMBOL_TEMPLATE,
	SKD_IR_SYMBOL_GLOBAL,
	SKD_IR_SYMBOL_ALIAS,
	SKD_IR_SYMBOL_COUNT
};
typedef enum SKDIRSymbolKind SKDIRSymbolKind;
typedef SKDUint32 (*SKDIRRemap)(void* udata, SKDIRSymbolKind kind, SKDUint32 id);

#define SKD_IR_SYMBOL_PACK(kind, id) ((SKDUint32)(id) << 2 | (kind))
#define SKD_IR_SYMBOL_KIND(value)    ((SKDIRSymbolKind)((value) & 3))
#define SKD_IR_SYMBOL_ID(value)      ((value) >> 2)

struct SKDIRSymbol {
	SKDString      name;
	const SKDType* type;
	SKDIRLinkage   linkage;
	SKDUint32      overload;
	SKDUint32      file;
};

struct SKDIRSymbolTable {
	SKDTable    by_name;
	const void* buffers[SKD_IR_SYMBOL_COUNT];
	SKDLength   lengths[SKD_IR_SYMBOL_COUNT];
};

struct SKDIRFunction {
	SKDIRSymbol     symbol;
	SKDIRValueInfos values;
	SKDIRValues     args;   // values of the parameters
	SKDIRBlocks     blocks; // the body first, or none for a declaration
	SKDIRBindings   inputs;
	SKDIRBindings   outputs;
	SKDIRCallees    callees;
	const SKDType*  instance;
	SKDUint32       template_id;
	SKDUint32       workgroup[3];
	SKDUint16       opcode; // instruction a body-less function is lowered to, or NOP for none
	SKDUint8        intrinsic;
	SKDUint8        stage;
	SKDUint8        scope;  // least uniform region a call to it is allowed in
	SKDUint8        stages; // bit per entry stage it can be called from
	SKDUint8        modes;
	SKDUint8        inlining;
	SKDUint8        method;
};

struct SKDIRGlobal {
	SKDIRSymbol  symbol;
	SKDIRStorage storage;
	SKDIRBinding binding; // of a bound global
	SKDIRImms    data;
};

struct SKDIRAlias {
	SKDIRSymbol symbol;
};

struct SKDIRFile {
	SKDString name;
	SKDString path;
	SKDDigest hash;
};

struct SKDIRModule {
	SKDArena         arena;    // backed by skd_ir_module_init's context's system allocator
	SKDString        name;     // empty for a program
	SKDIRNames       imports;  // modules imported from
	SKDIRAliases     aliases;  // exported types, by exported name
	SKDIRFiles       files;
	SKDIRFunctions   functions;
	SKDIRFunctions   templates;
	SKDIRGlobals     globals;
	SKDTypes         named;    // types instructions name, by number
	SKDTable         naming;   // named, by type
	SKDLength        capacity; // the capacity of named
	SKDTypeTable     types;
	SKDIRSymbolTable symbols;
};

#define SKD_IR_STAGE_ALL ((1u << SKD_IR_STAGE_COUNT) - 2u) // all but none
#define SKD_IR_NONE_SIZE (2 + SKD_IR_LIMIT)                // header, result, and every operand

struct SKDIRInsertion {
	SKDVec(SKDIRCallee)    callees; // backed by scratch in an open function
	SKDTable               loops;   // loop bodies by block ID, backed by scratch in an open function
	SKDVec(SKDIRFrame)     frames;  // open blocks, backed by scratch in an open function
	SKDVec(SKDIRSlot)      insts;   // of the open blocks, backed by scratch in an open function
	SKDVec(SKDIRSlot)      allocas; // of the function, backed by scratch in an open function
	SKDVec(SKDIRBlock*)    blocks;  // backed by scratch in an open function
	SKDVec(SKDIRValueInfo) values;  // backed by scratch in an open function
	SKDIRFunction*         function;
	SKDLocation            location;
};

struct SKDIRBuilder {
	SKDIRModule*           module;
	const SKDAllocator*    allocator;              // The backing allocator for this builder, from the module arena
	SKDContext*            ctx;                    // The context for this builder
	SKDVec(SKDIRFunction*) functions;              // the module's, backed by the module arena
	SKDVec(SKDIRFunction*) templates;              // the module's, backed by the module arena
	SKDVec(SKDIRGlobal*)   globals;                // the module's, backed by the module arena
	SKDVec(SKDIRAlias)     aliases;
	SKDIRInsertion         insertion;
	SKDStatus              status;                 // builds are no-ops once it is not OK
	SKDType                none_type;              // type for no value
	SKDIRBlock             none_block;
	SKDIRFunction          none_function;
	SKDIRGlobal            none_global;
	SKDUint32              none[SKD_IR_NONE_SIZE]; // instruction returned by builds after a failure
};

SKD_INLINE SKDBool skd_ir_opcode_has_result(SKDUint32 opcode) {
	return opcode >= SKD_IR_OPCODE_COUNT || SKD_IR_OPCODES[opcode].results != 0;
}

SKD_INLINE SKDLength skd_ir_masks(SKDUint32 word) {
	return word & SKD_IR_MORE ? ((word >> SKD_IR_COUNT_SHIFT) + 27) / 32 : 0;
}

SKD_INLINE SKDLength skd_ir_head(SKDUint32 word) {
	return 1 + skd_ir_masks(word) + skd_ir_opcode_has_result(word & SKD_IR_OPCODE_MASK);
}

SKD_INLINE SKDIROpcode skd_ir_opcode(const SKDIRInst* inst) {
	return (SKDIROpcode)(inst->word & SKD_IR_OPCODE_MASK);
}

SKD_INLINE SKDBool skd_ir_names_function(SKDUint32 opcode) {
	return opcode == SKD_IR_CALL;
}

SKD_INLINE SKDUint32 skd_ir_flags(const SKDIRInst* inst) {
	return inst->word >> SKD_IR_FLAGS_SHIFT & SKD_IR_FLAGS_MASK;
}

SKD_INLINE SKDIRValues skd_ir_operands(const SKDIRInst* inst) {
	const SKDLength head = skd_ir_head(inst->word);
	return skd_agg(SKDIRValues){ (SKDUint32*)inst + head, inst->word >> SKD_IR_COUNT_SHIFT };
}

SKD_INLINE SKDBool skd_ir_is_literal_at(const SKDIRInst* inst, SKDLength index) {
	const SKDUint32* const words = &inst->word;
	return index < 4
		? words[0] >> (SKD_IR_LITERAL_SHIFT + index) & 1u
		: (words[0] & SKD_IR_MORE) != 0 && (words[1 + (index - 4) / 32] >> ((index - 4) % 32) & 1u);
}

SKD_INLINE SKDIRValue skd_ir_result(const SKDIRInst* inst) {
	const SKDBool has = skd_ir_opcode_has_result(inst->word & SKD_IR_OPCODE_MASK);
	return has ? (&inst->word)[1 + skd_ir_masks(inst->word)] : SKD_IR_VALUE_NONE;
}

SKD_INLINE SKDUint32 skd_ir_index(const SKDIRInst* inst, SKDLength index) {
	return skd_slice_load(skd_ir_operands(inst), index);
}

SKD_INLINE SKDLength skd_ir_rank(const SKDIRInst* inst, SKDLength index) {
	SKDLength rank = 0;
	for (SKDLength i = 0; i < index; i++) {
		rank += skd_ir_is_literal_at(inst, i);
	}
	return rank;
}

SKD_INLINE SKDBool skd_ir_global_is_unset(const SKDIRGlobal* global) {
	return global->storage == SKD_IR_STORAGE_CONSTANT
	    && skd_slice_length(global->data) != skd_const_count(global->symbol.type);
}

SKD_INLINE SKDBool skd_ir_is_none(SKDIROperand operand) {
	return !operand.literal && operand.word == SKD_IR_VALUE_NONE;
}

SKD_INLINE SKDIROperand skd_ir_value(SKDIRValue value) {
	SKDIROperand operand = SKD_IR_NONE;
	operand.word = value;
	return operand;
}

SKD_INLINE SKDIROperand skd_ir_literal(SKDUint32 word) {
	SKDIROperand operand = skd_ir_value(word);
	operand.literal = true;
	return operand;
}

SKD_INLINE SKDIROperand skd_ir_operand(const SKDIRInst* inst, SKDLength index) {
	const SKDIRValues operands = skd_ir_operands(inst);
	SKDIROperand operand = skd_ir_value(skd_slice_load(operands, index));
	operand.literal = skd_ir_is_literal_at(inst, index);
	if (operand.literal && (inst->word & SKD_IR_WIDE)) {
		operand.high = skd_slice_load(operands, skd_slice_length(operands) + skd_ir_rank(inst, index));
		operand.wide = true;
	}
	return operand;
}

SKD_INLINE SKDBool skd_ir_operand_equal(SKDIROperand a, SKDIROperand b) {
	return a.word == b.word && a.high == b.high && a.literal == b.literal;
}

SKD_INLINE void skd_ir_inst_nop(SKDIRInst* inst) {
	inst->word = SKD_IR_NOP;
}

typedef struct SKDIRQuery SKDIRQuery;

// The positions, in the order of skd_ir_visit, where the ray query a value holds is live, and the
// slot of storage that the query takes. A value that holds no query has start 0.
struct SKDIRQuery {
	SKDUint32 start;
	SKDUint32 end;
	SKDUint32 slot;
};

SKD_INLINE SKDUint32 skd_ir_opcode_blocks(SKDIROpcode opcode) {
	switch (opcode) {
	case SKD_IR_IF:   case SKD_IR_IF_CONST:   return 2;
	case SKD_IR_LOOP: case SKD_IR_LOOP_CONST: return 1;
	default:                                  return 0;
	}
}

SKD_INLINE SKDBool skd_ir_is_if(SKDUint32 opcode) {
	return opcode == SKD_IR_IF || opcode == SKD_IR_IF_CONST;
}

SKD_INLINE SKDIRBlock* skd_ir_body(const SKDIRFunction* function) {
	return skd_slice_length(function->blocks) != 0 ? *skd_slice_data(function->blocks) : SKD_NULLPTR;
}

SKD_INLINE SKDUint32 skd_ir_block_of(const SKDIRInst* inst, SKDLength index) {
	const SKDIRValues operands = skd_ir_operands(inst);
	const SKDLength first = skd_slice_length(operands) - skd_ir_opcode_blocks(skd_ir_opcode(inst));
	return skd_slice_load(operands, first + index);
}

SKD_INLINE SKDIRBlock* skd_ir_block(const SKDIRFunction* function, const SKDIRInst* inst,
                                    SKDLength index)
{
	return skd_slice_load(function->blocks, skd_ir_block_of(inst, index));
}

SKD_INLINE SKDLength skd_ir_count_run(const SKDIRBlock* block, SKDLength from, SKDIROpcode opcode) {
	const SKDIRInsts insts = block->insts;
	const SKDLength n = skd_slice_length(insts);
	SKDLength i = from;
	while (i < n && skd_ir_opcode(skd_slice_load(insts, i).inst) == opcode) {
		i++;
	}
	return i - from;
}

SKD_INLINE SKDLength skd_ir_count_phis(const SKDIRBlock* block, SKDLength from) {
	return skd_ir_count_run(block, from, SKD_IR_PHI);
}

SKD_INLINE SKDLength skd_ir_count_allocas(const SKDIRBlock* block) {
	return skd_ir_count_run(block, 0, SKD_IR_ALLOCA);
}

SKD_INLINE SKDIRInst* skd_ir_block_tail(const SKDIRBlock* block) {
	const SKDIRInsts insts = block->insts;
	const SKDLength n = skd_slice_length(insts);
	return n != 0 ? skd_slice_addr(insts, n - 1)->inst : SKD_NULLPTR;
}

SKD_INLINE SKDIRBlock* skd_ir_next(const SKDIRFunction* fn, const SKDIRBlock* block) {
	const SKDIRInst* const tail = skd_ir_block_tail(block);
	return tail && skd_ir_opcode(tail) == SKD_IR_BR
		? skd_slice_load(fn->blocks, *skd_slice_data(skd_ir_operands(tail)))
		: SKD_NULLPTR;
}

SKD_INLINE SKDBool skd_ir_block_yields(const SKDIRFunction* fn, const SKDIRBlock* block) {
	for (const SKDIRBlock* next = block; next; next = skd_ir_next(fn, block)) {
		block = next;
	}
	const SKDIRInst* const last = skd_ir_block_tail(block);
	return last && skd_ir_opcode(last) == SKD_IR_YIELD;
}

SKD_INLINE const SKDType* skd_ir_value_type(const SKDIRFunction* fn, SKDIRValue value) {
	return value == SKD_IR_VALUE_NONE || value >= skd_slice_length(fn->values)
		? SKD_NULLPTR
		: skd_slice_addr(fn->values, value)->type;
}

SKD_INLINE SKDIRInst* skd_ir_value_def(const SKDIRFunction* fn, SKDIRValue value) {
	return value < skd_slice_length(fn->values)
		? skd_slice_addr(fn->values, value)->def
		: SKD_NULLPTR;
}

SKD_INLINE SKDUint64 skd_ir_bind_slot(SKDIRBindCounts counts, SKDIRBinding binding) {
	SKDUint64 offset = 0;
	if (binding.kind == SKD_IR_BIND_STORAGE) {
		offset = counts.constants;
	} else if (binding.kind == SKD_IR_BIND_IMAGE) {
		offset = counts.textures;
	} else if (binding.kind == SKD_IR_BIND_ACCELERATION) {
		offset = counts.textures + counts.images;
	}
	return binding.number + offset;
}

SKD_INLINE SKDBool skd_ir_is_ray_query(SKDUint32 opcode) {
	return opcode >= SKD_IR_RAYQUERY && opcode <= SKD_IR_RQWORLDTOOBJECT;
}

SKD_INLINE SKDBool skd_ir_bind_is_handle(SKDIRBind kind) {
	return kind >= SKD_IR_BIND_IMAGE && kind <= SKD_IR_BIND_ACCELERATION;
}

SKD_INLINE SKDString skd_ir_opcode_name(SKDIROpcode opcode) {
	return SKD_IR_OPCODES[opcode].name;
}

SKD_INLINE SKDIROpcode skd_ir_dense(SKDIROpcode opcode) {
	const SKDUint16 dense = SKD_IR_OPCODES[opcode].dense;
	return dense ? (SKDIROpcode)dense : opcode;
}

SKD_INLINE SKDIROpcode skd_ir_plain(SKDIROpcode opcode) {
	const SKDUint16 plain = SKD_IR_OPCODES[opcode].plain;
	return plain ? (SKDIROpcode)plain : opcode;
}

SKD_INLINE SKDBool skd_ir_opcode_commutes(SKDIROpcode opcode) {
	return SKD_IR_OPCODES[opcode].commutes;
}

SKD_INLINE SKDUint32 skd_ir_opcode_effect(SKDUint32 opcode) {
	return SKD_IR_OPCODES[opcode].effect;
}

SKD_INLINE SKDIRScope skd_ir_opcode_scope(SKDUint32 opcode) {
	return (SKDIRScope)SKD_IR_OPCODES[opcode].scope;
}

SKD_INLINE SKDUint8 skd_ir_opcode_stages(SKDUint32 opcode) {
	return (SKDUint8)(SKD_IR_OPCODES[opcode].stages << 1);
}

SKD_INLINE SKDUint32 skd_ir_effect(const SKDIRInst* inst) {
	return SKD_IR_OPCODES[skd_ir_opcode(inst)].effect;
}

SKD_INLINE SKDIRPhase skd_ir_opcode_phase(SKDUint32 opcode) {
	return (SKDIRPhase)SKD_IR_OPCODES[opcode].phase;
}

SKD_INLINE SKDIRDepth skd_ir_depth(const SKDIRFunction* fn) {
	return (SKDIRDepth)(fn->modes / SKD_IR_MODE_DEPTH_GREATER & 3u);
}

SKD_INLINE SKDUint8 skd_ir_depth_mode(SKDIRDepth depth) {
	return (SKDUint8)((SKDUint32)depth * SKD_IR_MODE_DEPTH_GREATER);
}

SKD_API SKDIROpcode skd_ir_pick(SKDUint32 op, SKDScalarKind kind, SKDUint32 operands);
SKD_API SKDBool skd_ir_is_fixed(SKDUint32 opcode, SKDLength index);
SKD_API SKDBool skd_ir_is_typed(SKDUint32 opcode);
SKD_API SKDBool skd_ir_is_masked(SKDUint32 opcode);
SKD_API SKDBool skd_ir_is_atomic(SKDUint32 opcode);
SKD_API SKDBool skd_ir_is_scan(SKDUint32 opcode);
SKD_API SKDLength skd_ir_find_invalid_operand(SKDUint32 opcode, SKDIRValues operands);
SKD_API SKDUint64 skd_ir_identity(SKDUint32 opcode, SKDScalarType scalar);
SKD_API SKDLength skd_ir_image_mask(SKDUint32 opcode);
SKD_API SKDLength skd_ir_image_operand(const SKDIRInst* inst, SKDIRImageOperand bit);
SKD_API SKDLength skd_ir_image_count(const SKDIRInst* inst);

SKD_API SKDLength skd_ir_inst_size(const SKDIRInst* inst);
SKD_API SKDBool skd_ir_is_constant(const SKDIRFunction* function, const SKDIRInst* inst,
                                   SKDLength index);
SKD_API const SKDIRInst* skd_ir_operand_def(const SKDIRFunction* function, const SKDIRInst* inst,
                                            SKDLength index);
SKD_API SKDBool skd_ir_is_constant_construct(const SKDIRFunction* function, const SKDIRInst* inst);
SKD_API SKDBool skd_ir_is_constant_operand(const SKDIRFunction* function, const SKDIRInst* inst,
                                           SKDLength index);
SKD_API SKDUint32 skd_ir_result_count(const SKDIRModule* module, const SKDIRFunction* function,
                                      const SKDIRInst* inst);
SKD_API SKDString skd_ir_stage_name(SKDIRStage stage);
SKD_API SKDString skd_ir_scope_name(SKDIRScope scope);
SKDString skd_ir_intrinsic_name(SKDIRIntrinsic intrinsic);
SKDBool skd_ir_intrinsic_is_constant(SKDIRIntrinsic intrinsic);
SKDUint64 skd_ir_intrinsic_value(SKDIRIntrinsic intrinsic, const SKDType* type);
SKD_API SKDBool skd_ir_stage_find(SKDString name, SKDIRStage* stage);
SKD_API SKDString skd_ir_context_name(SKDIRContext context);
SKD_API SKDString skd_ir_context_type(SKDIRContext context);
SKD_API SKDUint8 skd_ir_context_stages(SKDIRContext context);
SKD_API SKDBool skd_ir_context_typed(SKDIRContext context, const SKDType* type);
SKD_API SKDString skd_ir_builtin_name(SKDIRBuiltin builtin);
SKD_API SKDString skd_ir_bind_name(SKDIRBind kind);
SKD_API SKDString skd_ir_builtin_type(SKDIRBuiltin builtin);
SKD_API SKDUint32 skd_ir_builtin_length(SKDIRBuiltin builtin);
SKD_API SKDBool skd_ir_builtin_typed(SKDIRBuiltin builtin, const SKDType* type);
SKD_API SKDBool skd_ir_bind_is_buffer(SKDIRBind kind);
SKD_API SKDBool skd_ir_bind_takes(SKDIRBind kind, const SKDType* type);
SKD_API SKDIRSet skd_ir_bind_set(SKDIRBind kind);
SKD_API SKDSpace skd_ir_bind_space(SKDIRBind kind);
SKD_API SKDLayoutRule skd_ir_bind_layout(SKDIRBind kind);
SKD_API SKDIRBindCounts skd_ir_bind_counts(const SKDIRModule* module);
SKD_API void skd_ir_reach(const SKDIRModule* module, const SKDIRFunction* fn, SKDUint8* marks,
                          SKDUint32* stack);
SKD_API void skd_ir_handles(const SKDIRModule* module, const SKDIRFunction* fn, SKDUint8* kinds);
SKD_API SKDIRValue skd_ir_handle_root(const SKDIRFunction* fn, SKDIRValue pointer);
SKD_API const SKDIRInst* skd_ir_image_source(const SKDIRFunction* fn, SKDIRValue image);
SKD_API void skd_ir_mark_sample(const SKDIRFunction* fn, const SKDIRInst* inst, SKDUint8* marks);
SKD_API SKDBool skd_ir_bind_allowed(SKDIRBind kind, SKDIRBuiltin builtin, SKDIRStage stage,
                                    SKDBool output);
SKD_API SKDBool skd_ir_bind_occupy(SKDContext* ctx, SKDTable* slots, SKDIRBind kind,
                                   SKDUint32 number, const SKDType* type, SKDUint32 index,
                                   SKDUint32* other);
SKD_API SKDBool skd_ir_builtin_find(SKDString name, SKDIRBuiltin* builtin);
SKD_API SKDBool skd_ir_bind_find(SKDString name, SKDIRBind* kind, SKDIRBuiltin* builtin);

SKD_API void skd_ir_encode(SKDIRInst* inst, SKDUint32 opcode, SKDUint32 flags, SKDIRValue result,
                           const SKDIROperand* operands, SKDUint32 count);
SKD_API SKDBool skd_ir_inst_new(SKDContext* ctx, const SKDAllocator* allocator, SKDUint32 opcode,
                                SKDUint32 flags, SKDIRValue result, const SKDIROperand* operands,
                                SKDUint32 count, SKDIRInst** inst);
SKD_API void skd_ir_rebuild(SKDIRModule* module, SKDContext* ctx, SKDIRFunction* function,
                            SKDIRSlot* slot, SKDIROpcode opcode, const SKDIROperand* operands,
                            SKDUint32 count);
SKD_API void skd_ir_rewrite(SKDIRModule* module, SKDContext* ctx, SKDIRFunction* function,
                            SKDIRSlot* slot, SKDIROperand* replace, SKDLength count);
SKD_API void skd_ir_store_operand(SKDIRInst* inst, SKDLength index, SKDIROperand operand);
SKD_API SKDBool skd_ir_falls_through(const SKDIRFunction* function, const SKDIRInst* inst);
SKDBool skd_ir_has_const_ops(const SKDIRFunction* fn);
const SKDIRGlobal* skd_ir_find_unset(const SKDIRModule* module, const SKDIRFunction* fn);
void skd_ir_find_nonuniform(const SKDIRModule* module, const SKDIRFunction* fn, SKDBitset* values);
SKDUint32 skd_ir_find_query_slots(SKDContext* ctx, const SKDIRFunction* fn,
                                  SKDVec(SKDIRQuery)* queries);
SKD_API SKDBool skd_ir_find_symbol(SKDIRModule* module, SKDContext* ctx, SKDString name,
                                   SKDIRSymbolKind kind, SKDLength* cursor, SKDUint32* id);
const SKDIRGlobal* skd_ir_loaded_constant(const SKDIRModule* module, const SKDIRFunction* fn,
                                          const SKDIRInst* inst);
SKD_API SKDBool skd_ir_visit(const SKDIRFunction* function, const SKDIRBlock* block,
                             SKDIRVisit visit, void* udata);
SKD_API SKDUint32 skd_ir_fast_imply(SKDUint32 fast);
SKD_API SKDUint32 skd_ir_block_fast(const SKDIRBlock* block);
SKD_API SKDString skd_ir_fast_name(SKDIRFastBit bit);
SKD_API void skd_ir_inst_erase(const SKDIRModule* module, SKDIRFunction* function,
                               const SKDIRInst* inst);
SKD_API void skd_ir_block_erase(const SKDIRModule* module, SKDIRFunction* function,
                                const SKDIRBlock* block);

SKD_API void skd_ir_module_init(SKDIRModule* module, SKDContext* ctx);
void skd_ir_module_reset(SKDIRModule* module, SKDContext* ctx);
SKD_API void skd_ir_module_fini(SKDIRModule* module);
SKD_API SKDStatus skd_ir_module_clone(SKDIRModule* clone, const SKDIRModule* module,
                                      SKDContext* ctx);
SKD_API SKDStatus skd_ir_module_extract(SKDIRModule* piece, const SKDIRModule* module,
                                        SKDWords functions, SKDLength n_bodies, SKDContext* ctx);
SKD_API void skd_ir_strip(SKDIRModule* module);

SKD_API const SKDType* skd_ir_operand_type(const SKDIRModule* module, const SKDIRFunction* function,
                                           const SKDIRInst* inst, SKDLength index);
SKD_API SKDIRLiteral skd_ir_operand_literal(const SKDIRModule* module,
                                            const SKDIRFunction* function, const SKDIRInst* inst,
                                            SKDLength index);
SKD_API SKDBool skd_ir_narrow(const SKDIRModule* module, const SKDIRFunction* function,
                              const SKDIRInst* inst, SKDIROperand* operands);
SKD_API SKDIROperand skd_ir_literal_of(const SKDType* type, SKDUint64 imm);
SKD_API SKDUint64 skd_ir_literal_imm(const SKDType* type, SKDIROperand operand);
SKD_API SKDBool skd_ir_fold_compare(SKDUint32 opcode, const SKDIROperand* pair,
                                    SKDIROperand* folded);
SKD_API SKDBool skd_ir_name_type(SKDIRModule* module, SKDContext* ctx, const SKDType* type,
                                 SKDUint32* index);
SKD_API SKDBool skd_ir_add_constants(SKDIRModule* module, SKDContext* ctx,
                                     const SKDIRGlobal* constants, SKDLength count);

SKD_API void skd_ir_builder_init(SKDIRBuilder* builder, SKDIRModule* module, SKDContext* ctx);
SKD_API SKDStatus skd_ir_builder_finish(SKDIRBuilder* builder);
SKD_API void skd_ir_builder_fini(SKDIRBuilder* builder);
SKD_API SKDLocation skd_ir_builder_locate(SKDIRBuilder* builder, SKDLocation location);
SKD_API SKDIRGlobal* skd_ir_builder_global(SKDIRBuilder* builder, SKDUint32 index);
SKD_API const SKDType* skd_ir_builder_value_type(const SKDIRBuilder* builder, SKDIRValue value);
SKD_API SKDIRInst* skd_ir_builder_def(const SKDIRBuilder* builder, SKDIRValue value);
SKD_API SKDIRBlock* skd_ir_builder_block(SKDIRBuilder* builder, SKDUint32 block);
SKD_API SKDIRBlock* skd_ir_builder_current(SKDIRBuilder* builder);
void skd_ir_builder_backup_insertion(SKDIRBuilder* builder, SKDIRInsertion* insertion);
void skd_ir_builder_restore_insertion(SKDIRBuilder* builder, const SKDIRInsertion* insertion);

SKD_API SKDIRGlobal* skd_ir_global_declare(SKDIRBuilder* builder, SKDString name,
                                           const SKDType* type, SKDIRStorage storage,
                                           SKDIRLinkage linkage);
SKD_API SKDIRGlobal* skd_ir_constant_define(SKDIRBuilder* builder, SKDString name,
                                            const SKDType* type, const SKDUint64* values,
                                            SKDLength count);
SKD_API SKDIRGlobal* skd_ir_global_bind(SKDIRBuilder* builder, SKDString name, const SKDType* type,
                                        SKDIRBinding binding);
SKD_API void skd_ir_alias_add(SKDIRBuilder* builder, SKDString name, const SKDType* type,
                              SKDUint32 file);
SKD_API SKDIRGlobal* skd_ir_global_add(SKDIRBuilder* builder, const SKDIRGlobal* from,
                                       SKDString name, const SKDType* type);
SKD_API SKDIRFunction* skd_ir_function_add(SKDIRBuilder* builder, const SKDIRFunction* from,
                                           SKDString name, const SKDType* type, SKDBool generic);
SKD_API SKDIRFunction* skd_ir_function_declare(SKDIRBuilder* builder, SKDString name,
                                               const SKDType* type, SKDBool generic);
SKD_API SKDIRFunction* skd_ir_function_begin(SKDIRBuilder* builder, SKDString name,
                                             const SKDType* type, SKDIRLinkage linkage,
                                             SKDBool generic);
SKD_API SKDBool skd_ir_function_resume(SKDIRBuilder* builder, SKDIRFunction* function);
SKD_API SKDBool skd_ir_function_end(SKDIRBuilder* builder);
SKD_API SKDBool skd_ir_block_begin(SKDIRBuilder* builder, SKDUint32 block);
SKD_API SKDBool skd_ir_block_end(SKDIRBuilder* builder);

SKD_API SKDIRInst* skd_ir_build(SKDIRBuilder* builder, SKDIROpcode opcode,
                                const SKDIROperand* operands, SKDUint32 count,
                                const SKDType* const* types, SKDUint32 results);
SKD_API SKDIROperand skd_ir_build_value(SKDIRBuilder* builder, SKDIROpcode opcode,
                                        const SKDType* type, const SKDIROperand* operands,
                                        SKDUint32 count);
SKD_API SKDIROperand skd_ir_build_unary(SKDIRBuilder* builder, SKDIROpcode opcode,
                                        const SKDType* type, SKDIROperand a);
SKD_API SKDIROperand skd_ir_build_binary(SKDIRBuilder* builder, SKDIROpcode opcode,
                                         const SKDType* type, SKDIROperand a, SKDIROperand b);
SKD_API SKDIROperand skd_ir_build_ternary(SKDIRBuilder* builder, SKDIROpcode opcode,
                                          const SKDType* type, SKDIROperand a, SKDIROperand b,
                                          SKDIROperand c);
SKD_API SKDIROperand skd_ir_build_cast(SKDIRBuilder* builder, SKDIROpcode opcode,
                                       const SKDType* type, SKDIROperand value,
                                       const SKDType* from);
SKD_API SKDIROperand skd_ir_build_literal(SKDIRBuilder* builder, const SKDType* type,
                                          SKDUint64 imm);
SKD_API SKDIROperand skd_ir_build_folded(SKDIRBuilder* builder, const SKDType* type,
                                         const SKDUint64* values, SKDLength* at);
#define SKD(name, text, kind, bits, ctype, ...) \
	SKD_API SKDIROperand skd_ir_build_##text(SKDIRBuilder* builder, ctype number);
#include "tab/scalar.inl"
SKD_API SKDIROperand skd_ir_build_number(SKDIRBuilder* builder, const SKDType* type,
                                         SKDSint64 number);
SKD_API SKDIROperand skd_ir_build_convert(SKDIRBuilder* builder, SKDIROperand value,
                                          const SKDType* from, const SKDType* to);
SKD_API SKDIRInst* skd_ir_build_template_call(SKDIRBuilder* builder, SKDUint32 template_id,
                                              const SKDType* callee, const SKDIROperand* operands,
                                              SKDUint32 count, const SKDType* const* types,
                                              SKDUint32 results);
SKD_API SKDUint32 skd_ir_build_if(SKDIRBuilder* builder, SKDIROperand condition, SKDIRScope scope);
SKD_API SKDUint32 skd_ir_build_if_const(SKDIRBuilder* builder, SKDIROperand condition);
SKD_API SKDUint32 skd_ir_build_loop_const(SKDIRBuilder* builder);
SKD_API SKDUint32 skd_ir_build_loop(SKDIRBuilder* builder, SKDIRScope scope);
SKD_API SKDUint32 skd_ir_build_branch(SKDIRBuilder* builder, SKDUint8 fast);
SKD_API void skd_ir_build_terminator(SKDIRBuilder* builder, SKDIROpcode opcode,
                                     const SKDIROperand* operands, SKDUint32 count);
SKD_API void skd_ir_build_edge(SKDIRBuilder* builder, SKDIROpcode opcode, SKDUint32 edge);

SKD_API void skd_ir_print(SKDStream* stream, const SKDIRModule* module);

struct SKDIRFeature {
	SKDString name;
	SKDBytes  payload;
};

typedef SKDSlice(const SKDIRFeature) SKDIRFeatures;

SKD_API SKDStatus skd_ir_instantiate(SKDIRModule* module, SKDIRFeatures features,
                                     const SKDEvalOptions* options, SKDContext* ctx,
                                     SKDIRLocate locate, const void* udata);

struct SKDIREditor {
	SKDIRModule*           module;
	SKDContext*            ctx;                    // The context for this editor
	SKDIRFunction*         function;
	SKDLength              values;
	SKDLength              capacity;               // blocks there is room for in the block table of the function
	SKDVec(SKDIRValueInfo) infos;                  // backed by a scratch arena of the context
	SKDVec(SKDIREdit)      edits;                  // backed by a scratch arena of the context
	SKDStatus              status;                 // edits are no-ops once it is not OK
	SKDType                none_type;
	SKDIRValueInfo         none_info;
	SKDIRBlock             none_block;
	SKDUint32              none[SKD_IR_NONE_SIZE]; // instruction returned by edits after a failure
};

SKD_API void skd_ir_editor_init(SKDIREditor* editor, SKDIRModule* module, SKDContext* ctx);
SKD_API void skd_ir_editor_fini(SKDIREditor* editor);
SKD_API void skd_ir_edit_begin(SKDIREditor* editor, SKDIRFunction* function);
SKD_API void skd_ir_edit_end(SKDIREditor* editor);
SKD_API const SKDIRValueInfo* skd_ir_edit_info(const SKDIREditor* editor, SKDIRValue value);
SKD_API const SKDType* skd_ir_edit_type(const SKDIREditor* editor, SKDIRValue value);
SKD_API const SKDType* skd_ir_edit_operand_type(const SKDIREditor* editor, const SKDIRInst* inst,
                                                SKDLength index);
SKD_API SKDIRValue skd_ir_edit_reserve(SKDIREditor* editor, SKDLength count);
SKD_API void skd_ir_edit_define(SKDIREditor* editor, SKDIRValue value, const SKDType* type,
                                SKDIRInst* inst);
SKD_API SKDIRBlock* skd_ir_edit_block(SKDIREditor* editor, const SKDIRSlot* slots, SKDLength count,
                                      SKDUint32* index);
SKD_API SKDIRInst* skd_ir_edit_new(SKDIREditor* editor, SKDUint32 opcode, SKDUint32 flags,
                                   SKDIRValue result, const SKDIROperand* operands,
                                   SKDUint32 count);
SKD_API void skd_ir_edit_build(SKDIREditor* editor, SKDIRBlock* block, SKDLength index,
                               SKDIROpcode opcode, const SKDType* const* types, SKDUint32 results,
                               const SKDIROperand* operands, SKDUint32 count, SKDIRValue* values);
SKD_API SKDIRValue skd_ir_edit_insert(SKDIREditor* editor, SKDIRBlock* block, SKDLength index,
                                      SKDIROpcode opcode, const SKDType* type,
                                      const SKDIROperand* operands, SKDUint32 count);

struct SKDIRCopy {
	SKDContext*        ctx;
	const SKDIRModule* from;
	SKDIRModule*       into;
	SKDTypeCloner*     types;
	SKDString          prefix;
	SKDIRRemap         remap;
	void*              udata;
};

void skd_ir_compact(SKDContext* ctx, SKDIRFunction* function, const SKDAllocator* scratch);
SKDIRCopy skd_ir_copy_make(SKDContext* ctx, const SKDIRModule* from, SKDIRModule* into,
                           SKDTypeCloner* types);
void skd_ir_copy_body(const SKDIRCopy* copy, SKDIRFunction* fn, const SKDIRFunction* source);
void skd_ir_widen(SKDIRModule* module, SKDContext* ctx);

SKD_EXTERN_C_END

#endif
