#include "skd_ir.h"
#include "skd_context.h"
#include "skd_fmt.h"
#include "skd_system.h"
#include "skd_stream.h"
#include "skd_type.h"
#include "skd_const.h"
#include "skd_math.h"
#include "skd_vm.h"

typedef struct SKDIRPrinter SKDIRPrinter;
typedef struct SKDIRTargets SKDIRTargets;

struct SKDIRFrame {
	SKDUint32 block;
	SKDUint32 current;
	SKDLength start;
	SKDUint32 loop;
};

struct SKDIRPrinter {
	SKDStream*           stream;
	const SKDIRModule*   module;
	const SKDIRFunction* function;
	SKDUint32            next;
	SKDLength            constants;
};

struct SKDIRTargets {
	SKDUint32 join;
	SKDUint32 body;
	SKDUint32 exit;
};

enum SKDIRAt {
	SKD_IR_AT_LANE, SKD_IR_AT_OTHER, SKD_IR_AT_COND, SKD_IR_AT_INDEX, SKD_IR_AT_I32, SKD_IR_AT_U32,
	SKD_IR_AT_F32, SKD_IR_AT_PACKED, SKD_IR_AT_FIXED, SKD_IR_AT_SECOND, SKD_IR_AT_IF,
	SKD_IR_AT_CALL, SKD_IR_AT_TYPED, SKD_IR_AT_INSERT, SKD_IR_AT_STORE, SKD_IR_AT_CONSTRUCT,
	SKD_IR_AT_RETURN, SKD_IR_AT_SAMPLE, SKD_IR_AT_ATOMIC, SKD_IR_AT_UINDEX, SKD_IR_AT_MODE,
	SKD_IR_AT_RAY
};
typedef enum SKDIRAt SKDIRAt;

#define SAME       SKD_IR_TYPES_SAME
#define SPLAT      SKD_IR_TYPES_SPLAT
#define MATRIX     SKD_IR_TYPES_MATRIX
#define W32        SKD_IR_TYPES_W32
#define COMPARE    SKD_IR_TYPES_COMPARE
#define PURE       SKD_IR_EFFECT_PURE
#define CONVERGENT SKD_IR_EFFECT_CONVERGENT
#define IMPURE     SKD_IR_EFFECT_IMPURE
#define DERIVATIVE SKD_IR_EFFECT_DERIVATIVE
#define READS      SKD_IR_EFFECT_READS

const SKDIROpcodeRow SKD_IR_OPCODES[] = {
#define SKD(name, text, commutes, effect, results, least, most, types, kinds, op, bools, sints, \
            uints, floats, spirv, std450, glsl, llvm, literal, dxil, air, extension, phase, eval, \
            demand, dense, plain, scope, stages) \
	{ SKD_STRING_INIT(text), commutes, effect, SKD_OPERATOR_##op, \
	  bools | sints << 1 | uints << 2 | floats << 3, results, least, most, types, \
	  SKD_IR_VERIFY_##kinds, SKD_IR_AT_##literal, SKD_IR_PHASE_##phase, SKD_IR_DEMAND_##demand, \
	  SKD_IR_##dense, SKD_IR_##plain, SKD_IR_SCOPE_##scope, stages },
#include "tab/ir_opcode.inl"
};

#undef READS
#undef DERIVATIVE
#undef IMPURE
#undef CONVERGENT
#undef PURE
#undef COMPARE
#undef W32
#undef MATRIX
#undef SPLAT
#undef SAME

const SKDIROperand SKD_IR_NONE = { SKD_IR_VALUE_NONE, 0, false, false };

#define SKD_IR_PICK_KEY(arity, op, kind) ((SKDUint64)(op) << 3 | ((arity) - 1) << 2 | (kind))
#define SKD_IR_PICK_0(arity, op, kind, name)
#define SKD_IR_PICK_1(arity, op, kind, name) \
	case SKD_IR_PICK_KEY(arity, SKD_OPERATOR_##op, SKD_SCALAR_KIND_##kind): return SKD_IR_##name;

SKDIROpcode skd_ir_pick(SKDUint32 op, SKDScalarKind kind, SKDUint32 operands) {
	if (operands - 1 >= 2) {
		return SKD_IR_NOP;
	}
	switch (SKD_IR_PICK_KEY(operands, op, kind)) {
#define SKD(name, text, commutes, effect, results, least, most, types, kinds, op, bools, sints, \
            uints, floats, ...) \
	SKD_IR_PICK_##bools(most, op, BOOL, name) SKD_IR_PICK_##sints(most, op, SINT, name) \
	SKD_IR_PICK_##uints(most, op, UINT, name) SKD_IR_PICK_##floats(most, op, FLOAT, name)
#include "tab/ir_opcode.inl"
	default: return SKD_IR_NOP;
	}
}

#undef SKD_IR_PICK_KEY
#undef SKD_IR_PICK_0
#undef SKD_IR_PICK_1

SKDLength skd_ir_inst_size(const SKDIRInst* inst) {
	const SKDLength count = inst->word >> SKD_IR_COUNT_SHIFT;
	const SKDLength highs = inst->word & SKD_IR_WIDE ? skd_ir_rank(inst, count) : 0;
	return skd_ir_head(inst->word) + count + highs;
}

SKDUint32 skd_ir_result_count(const SKDIRModule* module, const SKDIRFunction* function,
                              const SKDIRInst* inst)
{
	const SKDUint32 opcode = skd_ir_opcode(inst);
	const SKDType* callee = SKD_NULLPTR;
	if (opcode == SKD_IR_CALL) {
		callee = skd_slice_load(module->functions, skd_ir_index(inst, 0))->symbol.type;
	} else if (opcode == SKD_IR_CALL_CONST) {
		callee = skd_type_signature(skd_slice_addr(function->callees, skd_ir_index(inst, 0))->type);
	}
	const SKDType* const result = callee && callee->kind == SKD_TYPE_KIND_SIGNATURE
		? skd_type_result(callee)
		: SKD_NULLPTR;
	if (result) {
		return result->kind == SKD_TYPE_KIND_TUPLE ? (SKDUint32)skd_type_length(result) : 1;
	}
	return opcode < SKD_IR_OPCODE_COUNT ? SKD_IR_OPCODES[opcode].results : 1;
}

static SKDIRAt skd_ir_at(SKDUint32 opcode) {
	return opcode < SKD_IR_OPCODE_COUNT ? (SKDIRAt)SKD_IR_OPCODES[opcode].at : SKD_IR_AT_CALL;
}

SKDBool skd_ir_is_typed(SKDUint32 opcode) {
	return skd_ir_at(opcode) == SKD_IR_AT_TYPED;
}

SKDBool skd_ir_is_fixed(SKDUint32 opcode, SKDLength index) {
	const SKDIRAt at = skd_ir_at(opcode);
	return at == SKD_IR_AT_FIXED || (at == SKD_IR_AT_SECOND && index == 1)
	    || ((at == SKD_IR_AT_IF || at == SKD_IR_AT_MODE) && index != 0)
	    || (at == SKD_IR_AT_ATOMIC && index + 2 >= SKD_IR_OPCODES[opcode].least)
	    || ((at == SKD_IR_AT_CALL || at == SKD_IR_AT_TYPED) && index == 0)
	    || (at == SKD_IR_AT_SAMPLE && index == skd_ir_image_mask(opcode));
}

SKDBool skd_ir_is_masked(SKDUint32 opcode) {
	return skd_ir_at(opcode) == SKD_IR_AT_SAMPLE;
}

SKDBool skd_ir_is_atomic(SKDUint32 opcode) {
	return skd_ir_at(opcode) == SKD_IR_AT_ATOMIC;
}

SKDBool skd_ir_is_scan(SKDUint32 opcode) {
	return skd_ir_at(opcode) == SKD_IR_AT_MODE;
}

static SKDBool skd_ir_semantics_valid(SKDUint32 bits, SKDUint32 forbidden) {
	const SKDUint32 order = bits & SKD_IR_SEMANTICS_ORDERS;
	const SKDBool has_memory = (bits & SKD_IR_SEMANTICS_MEMORY) != 0;
	return (bits & ~(SKDUint32)(SKD_IR_SEMANTICS_ORDERS | SKD_IR_SEMANTICS_MEMORY)) == 0
	    && (order & (order - 1)) == 0 && (order & forbidden) == 0 && (order != 0) == has_memory;
}

SKDLength skd_ir_find_invalid_operand(SKDUint32 opcode, SKDIRValues operands) {
	const SKDLength n = skd_slice_length(operands);
	const SKDUint32* const word = skd_slice_data(operands);
	SKDBool valid[3] = { true, true, true };
	SKDLength first = 0;
	if (opcode == SKD_IR_BARRIER) {
		valid[0] = word[0] - SKD_IR_SCOPE_WORKGROUP <= 1u;
		valid[1] = word[1] <= SKD_IR_SCOPE_SIMDGROUP;
		valid[2] = skd_ir_semantics_valid(word[2], 0);
	} else if (opcode == SKD_IR_FENCE) {
		valid[0] = word[0] <= SKD_IR_SCOPE_SIMDGROUP;
		valid[1] = word[1] != 0 && skd_ir_semantics_valid(word[1], 0);
	} else if (skd_ir_is_atomic(opcode)) {
		const SKDUint32 forbidden = opcode == SKD_IR_ATOMICLOAD
			? SKD_IR_SEMANTICS_RELEASES
			: (opcode == SKD_IR_ATOMICSTORE ? SKD_IR_SEMANTICS_ACQUIRES : 0);
		first = n - 2;
		valid[0] = word[n - 2] <= SKD_IR_SCOPE_SIMDGROUP;
		valid[1] = skd_ir_semantics_valid(word[n - 1], forbidden);
	} else if (skd_ir_is_scan(opcode)) {
		const SKDUint32 cluster = n == 3 ? word[2] : 1;
		first = 1;
		valid[0] = word[1] <= SKD_IR_SCAN_EXCLUSIVE;
		valid[1] = (cluster & (cluster - 1)) == 0 && cluster - 1 < SKD_IR_CLUSTER_LIMIT;
	} else if (opcode == SKD_IR_SIMDBALLOTCOUNT) {
		first = 1;
		valid[0] = word[1] <= SKD_IR_SCAN_EXCLUSIVE;
	} else if (opcode == SKD_IR_QUADSWAP) {
		first = 1;
		valid[0] = word[1] <= SKD_IR_DIRECTION_DIAGONAL;
	}
	for (SKDLength i = 0; i < 3; i++) {
		if (!valid[i]) {
			return first + i;
		}
	}
	return n;
}

SKDUint64 skd_ir_identity(SKDUint32 opcode, SKDScalarType scalar) {
	const SKDUint64 ones = scalar.bits == 64 ? ~0ull : (1ull << scalar.bits) - 1;
	switch (opcode) {
	case SKD_IR_SIMDIMUL: return 1;
	case SKD_IR_SIMDIMIN: return ones >> 1;
	case SKD_IR_SIMDIMAX: return ones ^ ones >> 1;
	case SKD_IR_SIMDUMIN: case SKD_IR_SIMDBAND: return ones;
	case SKD_IR_SIMDLAND: return 1;
	case SKD_IR_SIMDFMUL: return skd_f32_bits(1.0f);
	case SKD_IR_SIMDFMIN: case SKD_IR_SIMDFMAX:
		return skd_f32_pack(opcode == SKD_IR_SIMDFMAX, SKD_F32_UEXP_MAX, 0);
	default: return 0;
	}
}

SKDLength skd_ir_image_mask(SKDUint32 opcode) {
	return (SKDLength)SKD_IR_OPCODES[opcode].least - 1;
}

static SKDLength skd_ir_image_walk(const SKDIRInst* inst, SKDUint32 until) {
	const SKDLength mask = skd_ir_image_mask(skd_ir_opcode(inst));
	const SKDUint32 bits = skd_ir_index(inst, mask);
	SKDLength index = mask + 1;
	for (SKDUint32 b = 1; b != 0 && b < until; b <<= 1) {
		if (bits & b) {
			index += b == SKD_IR_IMAGE_GRAD ? 2 : 1;
		}
	}
	return index;
}

SKDLength skd_ir_image_operand(const SKDIRInst* inst, SKDIRImageOperand bit) {
	const SKDUint32 bits = skd_ir_index(inst, skd_ir_image_mask(skd_ir_opcode(inst)));
	const SKDLength count = skd_slice_length(skd_ir_operands(inst));
	return (bits & (SKDUint32)bit) != 0 ? skd_ir_image_walk(inst, (SKDUint32)bit) : count;
}

SKDLength skd_ir_image_count(const SKDIRInst* inst) {
	return skd_ir_image_walk(inst, 0xffffffffu);
}

SKDBool skd_ir_is_constant(const SKDIRFunction* function, const SKDIRInst* inst, SKDLength index) {
	const SKDType* const base = skd_type_nonref(skd_ir_value_type(function, skd_ir_index(inst, 0)));
	const SKDLength length = base ? skd_type_length(base) : 0;
	return skd_ir_is_literal_at(inst, index) && (length == 0 || skd_ir_index(inst, index) < length);
}

const SKDIRInst* skd_ir_operand_def(const SKDIRFunction* function, const SKDIRInst* inst,
                                    SKDLength index)
{
	const SKDUint32 value = skd_ir_index(inst, index);
	return skd_ir_is_literal_at(inst, index)
		? SKD_NULLPTR
		: skd_slice_addr(function->values, value)->def;
}

SKDBool skd_ir_is_constant_construct(const SKDIRFunction* function, const SKDIRInst* inst) {
	if (skd_ir_opcode(inst) != SKD_IR_CONSTRUCT) {
		return false;
	}
	for skd_slice_enumerate(i, skd_ir_operands(inst)) {
		if (!skd_ir_is_constant_operand(function, inst, i)) {
			return false;
		}
	}
	return true;
}

SKDBool skd_ir_is_constant_operand(const SKDIRFunction* function, const SKDIRInst* inst,
                                   SKDLength index)
{
	const SKDIRInst* const def = skd_ir_operand_def(function, inst, index);
	return def ? skd_ir_is_constant_construct(function, def) : skd_ir_is_literal_at(inst, index);
}

static SKDLength skd_ir_encoded_size(SKDUint32 opcode, const SKDIROperand* operands,
                                     SKDUint32 count)
{
	SKDLength literals = 0;
	SKDBool more = false, wide = false;
	for (SKDUint32 i = 0; i < count; i++) {
		if (!operands[i].literal) {
			continue;
		}
		literals++;
		more |= i >= 4;
		wide |= operands[i].wide;
	}
	const SKDLength masks = more ? (count + 27) / 32 : 0;
	return 1 + masks + skd_ir_opcode_has_result(opcode) + count + (wide ? literals : 0);
}

void skd_ir_encode(SKDIRInst* inst, SKDUint32 opcode, SKDUint32 flags, SKDIRValue result,
                   const SKDIROperand* operands, SKDUint32 count)
{
	SKDUint32* const words = (SKDUint32*)inst;
	const SKDBool has_result = skd_ir_opcode_has_result(opcode);
	SKDUint32 word = opcode | flags << SKD_IR_FLAGS_SHIFT | count << SKD_IR_COUNT_SHIFT;
	for (SKDUint32 i = 0; i < count; i++) {
		if (!operands[i].literal) {
			continue;
		}
		word |= i < 4 ? 1u << (SKD_IR_LITERAL_SHIFT + i) : SKD_IR_MORE;
		if (operands[i].wide) {
			word |= SKD_IR_WIDE;
		}
	}
	const SKDLength masks = skd_ir_masks(word);
	SKDUint32* const values = words + 1 + masks + has_result;
	SKDUint32* high = values + count;
	words[0] = word;
	skd_memory_fill(words + 1, 0, sizeof(SKDUint32) * masks);
	if (has_result) {
		words[1 + masks] = result;
	}
	for (SKDUint32 i = 0; i < count; i++) {
		values[i] = operands[i].word;
		if (operands[i].literal && i >= 4) {
			words[1 + (i - 4) / 32] |= 1u << ((i - 4) % 32);
		}
		if (operands[i].literal && (word & SKD_IR_WIDE)) {
			*high++ = operands[i].high;
		}
	}
}

SKDBool skd_ir_inst_new(SKDContext* ctx, const SKDAllocator* allocator, SKDUint32 opcode,
                        SKDUint32 flags, SKDIRValue result, const SKDIROperand* operands,
                        SKDUint32 count, SKDIRInst** inst)
{
	const SKDLength size = opcode == SKD_IR_PHI
		? 2 + (count + 27) / 32 + 2 * (SKDLength)count
		: skd_ir_encoded_size(opcode, operands, count);
	const SKDLength bytes = sizeof(SKDUint32) * size;
	SKDIRInst* const encoded =
		(SKDIRInst*)skd_alloc(ctx, allocator, bytes, SKD_ALIGNOF(SKDUint32), false);
	if (!encoded) {
		return false;
	}
	skd_ir_encode(encoded, opcode, flags, result, operands, count);
	*inst = encoded;
	return true;
}

static SKDBool skd_ir_is_long(const SKDType* type) {
	return type && (type->kind == SKD_TYPE_KIND_PARAM
		? skd_type_kinds(type) != 1u << SKD_SCALAR_KIND_FLOAT
		: skd_type_scalar_of(skd_type_underlying(type)).bits == 64);
}

static SKDUint32 skd_ir_extension(const SKDType* type, SKDUint32 word) {
	const SKDBool sign = type->kind == SKD_TYPE_KIND_PARAM
	                  || skd_type_scalar_of(skd_type_underlying(type)).kind == SKD_SCALAR_KIND_SINT;
	return skd_ir_is_long(type) && sign && word >> 31 ? 0xffffffffu : 0;
}

void skd_ir_rebuild(SKDIRModule* module, SKDContext* ctx, SKDIRFunction* fn, SKDIRSlot* slot,
                    SKDIROpcode opcode, const SKDIROperand* operands, SKDUint32 count)
{
	const SKDIRInst* const inst = slot->inst;
	const SKDIRValue result = skd_ir_result(inst);
	const SKDUint32 results = skd_ir_result_count(module, fn, inst);
	const SKDAllocator* const allocator = &module->arena.allocator;
	const SKDUint32 flags = skd_ir_flags(inst);
	skd_ir_inst_new(ctx, allocator, opcode, flags, result, operands, count, &slot->inst);
	for (SKDUint32 i = 0; i < results; i++) {
		skd_slice_addr(fn->values, result + i)->def = slot->inst;
	}
}

static SKDBool skd_ir_replaced(const SKDIRInst* inst, const SKDIROperand* replace, SKDLength count)
{
	const SKDIRValues words = skd_ir_operands(inst);
	for skd_slice_enumerate(i, words) {
		const SKDUint32 word = skd_slice_load(words, i);
		if (!skd_ir_is_literal_at(inst, i) && word < count && !skd_ir_is_none(replace[word])) {
			return true;
		}
	}
	return false;
}

void skd_ir_rewrite(SKDIRModule* module, SKDContext* ctx, SKDIRFunction* fn, SKDIRSlot* slot,
                    SKDIROperand* replace, SKDLength count)
{
	SKDIRInst* const inst = slot->inst;
	const SKDUint32 n = inst->word >> SKD_IR_COUNT_SHIFT;
	const SKDBool literals = n == 2 && skd_ir_is_literal_at(inst, 0) && skd_ir_is_literal_at(inst, 1);
	// Most instructions have no operand replaced and no pair of literals to fold. They return here,
	// before their operands are decoded.
	if (!literals && !skd_ir_replaced(inst, replace, count)) {
		return;
	}
	const SKDIROpcode opcode = skd_ir_opcode(inst);
	const SKDIRValue result = skd_ir_result(inst);
	SKDIROperand operands[SKD_IR_LIMIT];
	SKDIROperand folded;
	SKDBool changed = false;
	for (SKDUint32 i = 0; i < n; i++) {
		SKDIROperand operand = skd_ir_operand(inst, i);
		// Follow the chain to its end because a replacement may itself be replaced.
		while (!operand.literal && operand.word < count && !skd_ir_is_none(replace[operand.word])) {
			operand = replace[operand.word];
			changed = true;
		}
		operands[i] = operand;
	}
	if (result < count && n == 2 && skd_ir_fold_compare(opcode, operands, &folded)) {
		replace[result] = folded;
		skd_ir_inst_erase(module, fn, inst);
		skd_ir_inst_nop(inst);
	} else if (changed) {
		skd_ir_rebuild(module, ctx, fn, slot, opcode, operands, n);
	}
}

void skd_ir_store_operand(SKDIRInst* inst, SKDLength index, SKDIROperand operand) {
	SKDIROperand operands[SKD_IR_LIMIT];
	const SKDUint32 count = inst->word >> SKD_IR_COUNT_SHIFT;
	const SKDIRValue result = skd_ir_result(inst);
	for (SKDUint32 i = 0; i < count; i++) {
		operands[i] = skd_ir_operand(inst, i);
	}
	operands[index] = operand;
	skd_ir_encode(inst, skd_ir_opcode(inst), skd_ir_flags(inst), result, operands, count);
}

// Breaks inside a nested loop belong to that loop.
static SKDBool skd_ir_breaks(const SKDIRFunction* fn, const SKDIRBlock* block) {
	for (; block; block = skd_ir_next(fn, block)) {
		for skd_slice_each(const SKDIRSlot, elem, block->insts) {
			const SKDIRInst* const inst = elem->inst;
			const SKDIROpcode opcode = skd_ir_opcode(inst);
			const SKDUint32 blocks = opcode == SKD_IR_LOOP ? 0 : skd_ir_opcode_blocks(opcode);
			if (opcode == SKD_IR_BREAK) {
				return true;
			}
			for (SKDUint32 j = 0; j < blocks; j++) {
				if (skd_ir_breaks(fn, skd_ir_block(fn, inst, j))) {
					return true;
				}
			}
		}
	}
	return false;
}

typedef struct SKDIRUnsetRead SKDIRUnsetRead;

struct SKDIRUnsetRead {
	const SKDIRModule* module;
	const SKDIRGlobal* global;
};

static SKDBool skd_ir_check_unset_read(void* udata, SKDIRInst* inst) {
	SKDIRUnsetRead* const read = (SKDIRUnsetRead*)udata;
	const SKDIRGlobal* const global = skd_ir_opcode(inst) == SKD_IR_GLOBAL
		? skd_slice_load(read->module->globals, skd_ir_index(inst, 0))
		: SKD_NULLPTR;
	if (global && skd_ir_global_is_unset(global)) {
		read->global = global;
		return false;
	}
	return true;
}

const SKDIRGlobal* skd_ir_loaded_constant(const SKDIRModule* module, const SKDIRFunction* fn,
                                          const SKDIRInst* inst)
{
	if (skd_ir_opcode(inst) != SKD_IR_LOAD) {
		return SKD_NULLPTR;
	}
	const SKDIRInst* const source = skd_ir_value_def(fn, skd_ir_index(inst, 0));
	if (!source || skd_ir_opcode(source) != SKD_IR_GLOBAL) {
		return SKD_NULLPTR;
	}
	const SKDIRGlobal* const global = skd_slice_load(module->globals, skd_ir_index(source, 0));
	return global->storage == SKD_IR_STORAGE_CONSTANT ? global : SKD_NULLPTR;
}

static SKDIRSymbol* skd_ir_symbol_at(SKDIRModule* module, SKDUint32 kind, SKDLength id) {
	if (kind == SKD_IR_SYMBOL_FUNCTION) {
		return &skd_slice_load(module->functions, id)->symbol;
	} else if (kind == SKD_IR_SYMBOL_TEMPLATE) {
		return &skd_slice_load(module->templates, id)->symbol;
	} else if (kind == SKD_IR_SYMBOL_GLOBAL) {
		return &skd_slice_load(module->globals, id)->symbol;
	}
	return &skd_slice_addr(module->aliases, id)->symbol;
}

static SKDBool skd_ir_symbols_moved(const SKDIRSymbolTable* table, const void* const* buffers,
                                    const SKDLength* lengths)
{
	for (SKDUint32 kind = 0; kind < SKD_IR_SYMBOL_COUNT; kind++) {
		if (buffers[kind] != table->buffers[kind] || lengths[kind] < table->lengths[kind]) {
			return true;
		}
	}
	return false;
}

static void skd_ir_index_symbols(SKDIRModule* module, SKDContext* ctx) {
	SKDIRSymbolTable* const table = &module->symbols;
	const void* const buffers[SKD_IR_SYMBOL_COUNT] = {
		skd_slice_data(module->functions), skd_slice_data(module->templates),
		skd_slice_data(module->globals), skd_slice_data(module->aliases)
	};
	const SKDLength lengths[SKD_IR_SYMBOL_COUNT] = {
		skd_slice_length(module->functions), skd_slice_length(module->templates),
		skd_slice_length(module->globals), skd_slice_length(module->aliases)
	};
	if (skd_ir_symbols_moved(table, buffers, lengths)) {
		skd_table_clear(&table->by_name);
		skd_memory_fill(table->lengths, 0, sizeof table->lengths);
	}
	for (SKDUint32 kind = 0; kind < SKD_IR_SYMBOL_COUNT; kind++) {
		for (SKDLength id = table->lengths[kind]; id < lengths[kind]; id++) {
			const SKDIRSymbol* const symbol = skd_ir_symbol_at(module, kind, id);
			const SKDUint64 hash = skd_hash_string(SKD_HASH_SEED, symbol->name);
			skd_table_insert(ctx, &table->by_name, hash, SKD_IR_SYMBOL_PACK(kind, id));
		}
		table->buffers[kind] = buffers[kind];
		table->lengths[kind] = lengths[kind];
	}
}

static SKDBool skd_ir_symbol_name_equal(const void* udata, SKDUint32 value, const void* key) {
	SKDIRModule* const module = (SKDIRModule*)udata;
	const SKDIRSymbolKind kind = SKD_IR_SYMBOL_KIND(value);
	const SKDIRSymbol* const symbol = skd_ir_symbol_at(module, kind, SKD_IR_SYMBOL_ID(value));
	return skd_string_equal(symbol->name, *(const SKDString*)key);
}

SKDBool skd_ir_find_symbol(SKDIRModule* module, SKDContext* ctx, SKDString name,
                           SKDIRSymbolKind kind, SKDLength* cursor, SKDUint32* id)
{
	const SKDUint64 hash = skd_hash_string(SKD_HASH_SEED, name);
	const SKDTable* const by_name = &module->symbols.by_name;
	SKDUint32 value = 0;
	skd_ir_index_symbols(module, ctx);
	while (skd_table_next(by_name, hash, skd_ir_symbol_name_equal, module, &name, cursor, &value)) {
		if (SKD_IR_SYMBOL_KIND(value) == kind) {
			*id = SKD_IR_SYMBOL_ID(value);
			return true;
		}
	}
	return false;
}

SKDBool skd_ir_has_const_ops(const SKDIRFunction* fn) {
	for skd_slice_each(SKDIRBlock* const, block, fn->blocks) {
		for skd_slice_each(const SKDIRSlot, slot, (*block)->insts) {
			if (skd_ir_opcode_phase(skd_ir_opcode(slot->inst)) == SKD_IR_PHASE_CONST) {
				return true;
			}
		}
	}
	return false;
}

const SKDIRGlobal* skd_ir_find_unset(const SKDIRModule* module, const SKDIRFunction* fn) {
	SKDIRUnsetRead read = { module, SKD_NULLPTR };
	skd_ir_visit(fn, skd_ir_body(fn), skd_ir_check_unset_read, &read);
	return read.global;
}

typedef struct SKDIRNonuniform SKDIRNonuniform;

struct SKDIRNonuniform {
	const SKDIRModule*   module;
	const SKDIRFunction* fn;
	SKDBitset*           values;
	SKDBool              changed;
};

static void skd_ir_mark_nonuniform(SKDIRNonuniform* walk, SKDIRValue value) {
	if (skd_bitset_test(walk->values, value)) {
		return;
	}
	walk->changed = true;
	skd_bitset_mark(walk->values, value);
}

static SKDBool skd_ir_is_nonuniform(const SKDIRNonuniform* walk, const SKDIRInst* inst) {
	const SKDIROpcode opcode = skd_ir_opcode(inst);
	const SKDIRValues operands = skd_ir_operands(inst);
	if (opcode == SKD_IR_NURI || opcode == SKD_IR_CALL) {
		return true;
	}
	for skd_slice_enumerate(i, operands) {
		if (skd_ir_is_literal_at(inst, i) || skd_ir_is_fixed(opcode, i)) {
			continue;
		} else if (skd_bitset_test(walk->values, skd_slice_load(operands, i))) {
			return true;
		}
	}
	return false;
}

static SKDBool skd_ir_check_nonuniform(void* udata, SKDIRInst* inst) {
	SKDIRNonuniform* const walk = (SKDIRNonuniform*)udata;
	const SKDIRValue result = skd_ir_result(inst);
	if (!skd_ir_is_nonuniform(walk, inst)) {
		return true;
	} else if (skd_ir_opcode(inst) == SKD_IR_STORE) {
		SKDIRValue root = skd_ir_index(inst, 0);
		for (const SKDIRInst* def = skd_ir_value_def(walk->fn, root);
		     def && skd_ir_opcode(def) == SKD_IR_ACCESS; def = skd_ir_value_def(walk->fn, root))
		{
			root = skd_ir_index(def, 0);
		}
		skd_ir_mark_nonuniform(walk, root);
	}
	for (SKDUint32 n = skd_ir_result_count(walk->module, walk->fn, inst), i = 0; i < n; i++) {
		skd_ir_mark_nonuniform(walk, result + i);
	}
	return true;
}

void skd_ir_find_nonuniform(const SKDIRModule* module, const SKDIRFunction* fn, SKDBitset* values) {
	const SKDLength n_args = fn->stage == SKD_IR_STAGE_NONE ? skd_slice_length(fn->args) : 0;
	SKDIRNonuniform walk = { module, fn, values, true };
	skd_bitset_clear_range(values, 0, values->size);
	for (SKDLength i = 0; i < n_args; i++) {
		skd_bitset_mark(values, skd_slice_load(fn->args, i));
	}
	while (walk.changed) {
		walk.changed = false;
		skd_ir_visit(fn, skd_ir_body(fn), skd_ir_check_nonuniform, &walk);
	}
}

typedef struct SKDIRQueryWalk SKDIRQueryWalk;

struct SKDIRQueryWalk {
	SKDContext*          ctx;
	const SKDIRFunction* fn;
	SKDIRQuery*          queries;
	SKDVec(SKDIRValue)*  order;
	SKDUint32            at;
};

static void skd_ir_walk_queries(SKDIRQueryWalk* walk, const SKDIRBlock* block) {
	for (; block; block = skd_ir_next(walk->fn, block)) {
		for skd_slice_each(const SKDIRSlot, elem, block->insts) {
			const SKDIRInst* const inst = elem->inst;
			const SKDIROpcode opcode = skd_ir_opcode(inst);
			const SKDUint32 first = ++walk->at;
			for skd_slice_enumerate(i, skd_ir_operands(inst)) {
				if (!skd_ir_is_literal_at(inst, i) && walk->queries[skd_ir_index(inst, i)].start) {
					walk->queries[skd_ir_index(inst, i)].end = first;
				}
			}
			if (opcode == SKD_IR_RAYQUERY) {
				const SKDIRQuery query = { first, first, 0 };
				walk->queries[skd_ir_result(inst)] = query;
				skd_vec_push(walk->ctx, *walk->order, skd_ir_result(inst));
			}
			for (SKDUint32 m = skd_ir_opcode_blocks(opcode), j = 0; j < m; j++) {
				skd_ir_walk_queries(walk, skd_ir_block(walk->fn, inst, j));
			}
			if (opcode != SKD_IR_LOOP && opcode != SKD_IR_LOOP_CONST) {
				continue;
			}
			// A query from before a loop that the loop uses is live on every iteration.
			for skd_vec_each(const SKDIRValue, value, *walk->order) {
				SKDIRQuery* const query = &walk->queries[*value];
				if (query->start < first && query->end > first) {
					query->end = SKD_MAX(query->end, walk->at);
				}
			}
		}
	}
}

// Queries come in the order they start, and each takes the first slot that no live query holds.
SKDUint32 skd_ir_find_query_slots(SKDContext* ctx, const SKDIRFunction* fn,
                                  SKDVec(SKDIRQuery)* queries)
{
	const SKDLength n_values = skd_slice_length(fn->values);
	SKDVec(SKDIRValue) order = skd_acquire_scratch_vec(ctx, SKDIRValue, 8);
	SKDIRQueryWalk walk = { ctx, fn, SKD_NULLPTR, &order, 0 };
	SKDUint32 n_slots = 0;
	skd_vec_resize(ctx, *queries, n_values);
	skd_memory_fill(*queries, 0, sizeof **queries * n_values);
	walk.queries = *queries;
	skd_ir_walk_queries(&walk, skd_ir_body(fn));
	for skd_vec_enumerate(i, order) {
		SKDIRQuery* const query = &(*queries)[order[i]];
		SKDBool taken = true;
		for (query->slot = 0; taken; query->slot += taken) {
			taken = false;
			for (SKDLength j = 0; j < i && !taken; j++) {
				const SKDIRQuery* const before = &(*queries)[order[j]];
				taken = before->slot == query->slot && before->end >= query->start;
			}
		}
		n_slots = SKD_MAX(n_slots, query->slot + 1);
	}
	skd_release_scratch_vec(ctx, order);
	return n_slots;
}

// Instructions are visited before the nested blocks, and blocks a branch leads to after the block
// it ends. Null blocks are empty.
SKDBool skd_ir_visit(const SKDIRFunction* fn, const SKDIRBlock* block, SKDIRVisit visit,
                     void* udata)
{
	for (; block; block = skd_ir_next(fn, block)) {
		for skd_slice_each(const SKDIRSlot, elem, block->insts) {
			SKDIRInst* const inst = elem->inst;
			if (!visit(udata, inst)) {
				return false;
			}
			for (SKDUint32 m = skd_ir_opcode_blocks(skd_ir_opcode(inst)), j = 0; j < m; j++) {
				if (!skd_ir_visit(fn, skd_ir_block(fn, inst, j), visit, udata)) {
					return false;
				}
			}
		}
	}
	return true;
}

SKDBool skd_ir_falls_through(const SKDIRFunction* fn, const SKDIRInst* inst) {
	const SKDIROpcode opcode = skd_ir_opcode(inst);
	switch (opcode) {
	case SKD_IR_IF: case SKD_IR_IF_CONST:
		return skd_ir_block_yields(fn, skd_ir_block(fn, inst, 0))
		    || skd_ir_block_yields(fn, skd_ir_block(fn, inst, 1));
	case SKD_IR_LOOP:
		return skd_ir_breaks(fn, skd_ir_block(fn, inst, 0));
	default:
		return opcode < SKD_IR_YIELD;
	}
}

static const SKDString SKD_IR_FAST_NAMES[] = {
#define SKD(name, text, selector, ...) SKD_STRING_INIT(text),
#include "tab/ir_fast.inl"
};

SKDString skd_ir_fast_name(SKDIRFastBit bit) {
	return SKD_IR_FAST_NAMES[bit];
}

SKDUint32 skd_ir_fast_imply(SKDUint32 fast) {
	return fast & SKD_IR_FAST_ALLOWTRANSFORM
		? fast | SKD_IR_FAST_ALLOWREASSOC | SKD_IR_FAST_ALLOWCONTRACT
		: fast;
}

SKDUint32 skd_ir_block_fast(const SKDIRBlock* block) {
	return skd_ir_fast_imply(block->fast);
}

void skd_ir_inst_erase(const SKDIRModule* module, SKDIRFunction* fn, const SKDIRInst* inst) {
	const SKDIROpcode opcode = skd_ir_opcode(inst);
	const SKDIRValue result = skd_ir_result(inst);
	const SKDUint32 count = skd_ir_result_count(module, fn, inst);
	for (SKDUint32 i = 0; i < count; i++) {
		SKDIRValueInfo* const info = skd_slice_addr(fn->values, result + i);
		if (info->def == inst) {
			info->def = SKD_NULLPTR;
		}
	}
	for (SKDUint32 n = skd_ir_opcode_blocks(opcode), i = 0; i < n; i++) {
		skd_ir_block_erase(module, fn, skd_ir_block(fn, inst, i));
	}
	if (opcode == SKD_IR_BR) {
		const SKDUint32 target = *skd_slice_data(skd_ir_operands(inst));
		skd_ir_block_erase(module, fn, skd_slice_load(fn->blocks, target));
	}
}

void skd_ir_block_erase(const SKDIRModule* module, SKDIRFunction* fn, const SKDIRBlock* block) {
	for (; block; block = skd_ir_next(fn, block)) {
		for skd_slice_each(const SKDIRSlot, elem, block->insts) {
			if (skd_ir_opcode(elem->inst) != SKD_IR_BR) {
				skd_ir_inst_erase(module, fn, elem->inst);
			}
		}
	}
}

static void skd_ir_compact_block(const SKDIRFunction* fn, const SKDIRBlock* block,
                                 SKDIRBlock** table, SKDUint32* count)
{
	while (block) {
		const SKDIRBlock* next = SKD_NULLPTR;
		for skd_slice_each(const SKDIRSlot, elem, block->insts) {
			const SKDIRInst* const inst = elem->inst;
			const SKDIROpcode opcode = skd_ir_opcode(inst);
			const SKDBool branch = opcode == SKD_IR_BR;
			const SKDUint32 arms = branch ? 1 : skd_ir_opcode_blocks(opcode);
			const SKDIRValues operands = skd_ir_operands(inst);
			SKDUint32* const numbers = skd_slice_end(operands) - arms;
			const SKDUint32 first = *count;
			for (SKDUint32 k = 0; k < arms; k++) {
				table[(*count)++] = skd_slice_load(fn->blocks, numbers[k]);
				numbers[k] = first + k;
			}
			if (branch) {
				next = table[first];
				continue;
			}
			for (SKDUint32 k = 0; k < arms; k++) {
				skd_ir_compact_block(fn, table[first + k], table, count);
			}
		}
		block = next;
	}
}

void skd_ir_compact(SKDContext* ctx, SKDIRFunction* fn, const SKDAllocator* scratch) {
	SKDIRBlock** const blocks = skd_slice_data(fn->blocks);
	const SKDLength n_blocks = skd_slice_length(fn->blocks);
	SKDIRBlock** const table = SKD_ALLOC_ARRAY(ctx, scratch, SKDIRBlock*, n_blocks, false);
	SKDUint32 count = 1;
	table[0] = *blocks;
	skd_ir_compact_block(fn, table[0], table, &count);
	skd_memory_copy(blocks, table, sizeof(SKDIRBlock*) * count);
	fn->blocks = skd_agg(SKDIRBlocks){ blocks, count };
}

void skd_ir_module_init(SKDIRModule* module, SKDContext* ctx) {
	skd_memory_fill(module, 0, sizeof *module);
	skd_arena_init(&module->arena, ctx->system->allocator, 0);
	skd_ir_module_reset(module, ctx);
}

void skd_ir_module_reset(SKDIRModule* module, SKDContext* ctx) {
	const SKDLength size = (SKDLength)((SKDUint8*)(module + 1) - (SKDUint8*)&module->name);
	const SKDAllocator* const allocator = &module->arena.allocator;
	skd_memory_fill(&module->name, 0, size);
	skd_table_init(&module->naming, allocator, skd_acquire_seed(ctx));
	skd_type_table_init(&module->types, allocator, skd_acquire_seed(ctx));
	skd_table_init(&module->symbols.by_name, allocator, skd_acquire_seed(ctx));
}

static void skd_ir_strip_block(SKDIRBlock* block) {
	for skd_slice_each(SKDIRSlot, slot, block->insts) {
		slot->location = SKD_LOCATION_NONE;
	}
}

static void skd_ir_strip_functions(SKDIRFunctions functions) {
	for skd_slice_each(SKDIRFunction* const, elem, functions) {
		const SKDIRBlocks blocks = (*elem)->blocks;
		(*elem)->symbol.file = SKD_IR_FILE_NONE;
		for skd_slice_each(SKDIRBlock* const, block, blocks) {
			skd_ir_strip_block(*block);
		}
	}
}

void skd_ir_strip(SKDIRModule* module) {
	skd_memory_fill(&module->files, 0, sizeof module->files);
	for skd_slice_each(SKDIRAlias, elem, module->aliases) {
		elem->symbol.file = SKD_IR_FILE_NONE;
	}
	for skd_slice_each(SKDIRGlobal* const, elem, module->globals) {
		(*elem)->symbol.file = SKD_IR_FILE_NONE;
	}
	skd_ir_strip_functions(module->functions);
	skd_ir_strip_functions(module->templates);
}

void skd_ir_module_fini(SKDIRModule* module) {
	skd_arena_fini(&module->arena);
	skd_memory_fill(module, 0, sizeof *module);
}

// Literals, parameters, and none are not defined by any instruction.
static const SKDType* skd_ir_lane(const SKDType* type) {
	return type && (type->kind == SKD_TYPE_KIND_VECTOR || type->kind == SKD_TYPE_KIND_MATRIX)
		? skd_ir_lane(*skd_slice_data(type->parts))
		: type;
}

static const SKDType* skd_ir_part(const SKDType* type, SKDLength index) {
	if (!type) {
		return SKD_NULLPTR;
	} else if (type->kind != SKD_TYPE_KIND_STRUCT && type->kind != SKD_TYPE_KIND_TUPLE) {
		return skd_type_member(type, index);
	}
	return index < skd_type_length(type) ? skd_type_member(type, index) : SKD_NULLPTR;
}

static const SKDType* skd_ir_param(const SKDType* callee, SKDLength index) {
	const SKDType* const function = skd_type_signature(callee);
	const SKDTypes params = skd_type_params(function);
	SKDLength at = 0;
	if (skd_slice_length(skd_type_generics(function)) == 0) {
		return index - 1 < skd_slice_length(params) ? skd_slice_load(params, index - 1) : SKD_NULLPTR;
	}
	for skd_slice_enumerate(i, params) {
		const SKDBool is_static = skd_type_is_static(function, i);
		at += !is_static;
		if (at == index && !is_static) {
			return skd_slice_load(params, i);
		}
	}
	return SKD_NULLPTR;
}

static const SKDType* skd_ir_position_type(const SKDIRModule* module, const SKDIRFunction* fn,
                                           SKDIRTypeOf type_of, const void* udata,
                                           const SKDIRInst* inst, SKDLength index)
{
	const SKDUint32 opcode = skd_ir_opcode(inst);
	const SKDIRValues operands = skd_ir_operands(inst);
	SKDIRAt at;
	SKDLength pair;
	if (!skd_ir_is_literal_at(inst, index)) {
		return type_of(udata, skd_slice_load(operands, index));
	} else if (skd_ir_is_fixed(opcode, index)) {
		return &SKD_TYPE_U32;
	} else if (opcode == SKD_IR_PICK_CONST) {
		const SKDUint32 op = *skd_slice_data(operands);
		at = op >= SKD_OPERATOR_EQ && op <= SKD_OPERATOR_GEQ ? SKD_IR_AT_OTHER : SKD_IR_AT_LANE;
		pair = 3 - index;
	} else {
		at = skd_ir_at(opcode);
		pair = 1 - index;
	}
	const SKDType* const r = type_of(udata, skd_ir_result(inst));
	switch (at) {
	case SKD_IR_AT_OTHER:
		return pair < skd_slice_length(operands) && !skd_ir_is_literal_at(inst, pair)
			? skd_ir_lane(type_of(udata, skd_slice_load(operands, pair)))
			: SKD_NULLPTR;
	case SKD_IR_AT_COND: case SKD_IR_AT_IF: return index == 0 ? &SKD_TYPE_B32 : skd_ir_lane(r);
	case SKD_IR_AT_INDEX: case SKD_IR_AT_UINDEX: {
		const SKDType* const subscript = at == SKD_IR_AT_INDEX ? &SKD_TYPE_I32 : &SKD_TYPE_U32;
		return index + 1 == skd_slice_length(operands) ? subscript : skd_ir_lane(r);
	}
	case SKD_IR_AT_I32: return &SKD_TYPE_I32;
	case SKD_IR_AT_U32: return &SKD_TYPE_U32;
	case SKD_IR_AT_RAY:
		return index == 1 || index == 2
			? &SKD_TYPE_U32
			: (index == 4 || index == 6 ? &SKD_TYPE_F32 : SKD_NULLPTR);
	case SKD_IR_AT_F32: return &SKD_TYPE_F32;
	case SKD_IR_AT_PACKED: return index + 1 == skd_slice_length(operands)
		? skd_ir_lane(r)
		: &SKD_TYPE_U32;
	case SKD_IR_AT_TYPED:
		return skd_ir_lane(skd_slice_load(module->named, *skd_slice_data(operands)));
	case SKD_IR_AT_CALL: {
		const SKDType* const callee = opcode == SKD_IR_CALL
			? skd_slice_load(module->functions, *skd_slice_data(operands))->symbol.type
			: skd_slice_addr(fn->callees, *skd_slice_data(operands))->type;
		return skd_ir_param(callee, index);
	}
	case SKD_IR_AT_INSERT: {
		const SKDUint32 part = skd_ir_is_literal_at(inst, 2) ? skd_slice_load(operands, 2) : 0;
		return index == 2 ? &SKD_TYPE_I32 : skd_ir_part(r, part);
	}
	case SKD_IR_AT_STORE: case SKD_IR_AT_ATOMIC:
		return index != 0 && !skd_ir_is_literal_at(inst, 0)
			? skd_type_nonref(type_of(udata, *skd_slice_data(operands)))
			: SKD_NULLPTR;
	case SKD_IR_AT_CONSTRUCT:
		return r && r->kind == SKD_TYPE_KIND_VECTOR ? skd_ir_lane(r) : skd_ir_part(r, index);
	case SKD_IR_AT_RETURN: {
		const SKDType* const result = skd_type_result(fn->symbol.type);
		return result->kind == SKD_TYPE_KIND_TUPLE ? skd_ir_part(result, index) : result;
	}
	case SKD_IR_AT_SAMPLE: {
		const SKDBool gather = skd_ir_dense((SKDIROpcode)opcode) == SKD_IR_GATHER;
		return (gather && index == 2) || index == skd_ir_image_operand(inst, SKD_IR_IMAGE_OFFSET)
			? &SKD_TYPE_I32
			: &SKD_TYPE_F32;
	}
	default: return skd_ir_lane(r);
	}
}

static const SKDType* skd_ir_function_type_of(const void* udata, SKDIRValue value) {
	return skd_ir_value_type((const SKDIRFunction*)udata, value);
}

const SKDType* skd_ir_operand_type(const SKDIRModule* module, const SKDIRFunction* fn,
                                   const SKDIRInst* inst, SKDLength index)
{
	return skd_ir_position_type(module, fn, skd_ir_function_type_of, fn, inst, index);
}

SKDIROperand skd_ir_literal_of(const SKDType* type, SKDUint64 imm) {
	SKDIROperand operand = skd_ir_literal((SKDUint32)imm);
	if (skd_ir_is_long(type)) {
		operand.high = (SKDUint32)(imm >> 32);
		operand.wide = true;
	}
	return operand;
}

SKDUint64 skd_ir_literal_imm(const SKDType* type, SKDIROperand operand) {
	const SKDBool real = skd_type_kinds(skd_type_underlying(type)) == 1u << SKD_SCALAR_KIND_FLOAT;
	const SKDBool param = type->kind == SKD_TYPE_KIND_PARAM;
	if (real && param) {
		return skd_const_pack(operand.word, skd_const_round(&SKD_TYPE_F16, operand.word));
	} else if (real) {
		return operand.word;
	}
	const SKDUint32 high = operand.wide ? operand.high : skd_ir_extension(type, operand.word);
	const SKDUint64 imm = (SKDUint64)high << 32 | operand.word;
	return param ? imm : skd_const_normalize(type, imm);
}

SKDIRLiteral skd_ir_operand_literal(const SKDIRModule* module, const SKDIRFunction* function,
                                    const SKDIRInst* inst, SKDLength index)
{
	const SKDType* const type = skd_ir_operand_type(module, function, inst, index);
	return skd_agg(SKDIRLiteral){ type, skd_ir_literal_imm(type, skd_ir_operand(inst, index)) };
}

SKDBool skd_ir_narrow(const SKDIRModule* module, const SKDIRFunction* fn, const SKDIRInst* inst,
                      SKDIROperand* operands)
{
	for skd_slice_enumerate(i, skd_ir_operands(inst)) {
		const SKDType* const type = skd_ir_is_literal_at(inst, i)
			? skd_ir_operand_type(module, fn, inst, i)
			: SKD_NULLPTR;
		operands[i] = skd_ir_operand(inst, i);
		if (type && operands[i].high != skd_ir_extension(type, operands[i].word)) {
			return false;
		}
		operands[i].wide = false;
	}
	return true;
}

static void skd_ir_widen_function(SKDIRModule* module, SKDIRFunction* fn, SKDContext* ctx) {
	SKDIROperand operands[SKD_IR_LIMIT];
	for skd_slice_each(SKDIRBlock* const, elem, fn->blocks) {
		for skd_slice_each(SKDIRSlot, slot, (*elem)->insts) {
			const SKDIRInst* const inst = slot->inst;
			const SKDUint32 count = inst->word >> SKD_IR_COUNT_SHIFT;
			SKDBool wide = false;
			if (inst->word & SKD_IR_WIDE) {
				continue;
			}
			for (SKDUint32 k = 0; k < count; k++) {
				const SKDType* const type = skd_ir_is_literal_at(inst, k)
					? skd_ir_operand_type(module, fn, inst, k)
					: SKD_NULLPTR;
				operands[k] = skd_ir_operand(inst, k);
				if (skd_ir_is_long(type)) {
					operands[k] = skd_ir_literal_of(type, skd_ir_literal_imm(type, operands[k]));
					wide = true;
				}
			}
			if (wide) {
				skd_ir_rebuild(module, ctx, fn, slot, skd_ir_opcode(inst), operands, count);
			}
		}
	}
}

void skd_ir_widen(SKDIRModule* module, SKDContext* ctx) {
	for skd_slice_each(SKDIRFunction* const, elem, module->functions) {
		skd_ir_widen_function(module, *elem, ctx);
	}
}

SKDBool skd_ir_name_type(SKDIRModule* module, SKDContext* ctx, const SKDType* type,
                         SKDUint32* index)
{
	const SKDLength count = skd_slice_length(module->named);
	for (SKDLength i = module->naming.count; i < count; i++) {
		const SKDUint64 hash = skd_hash_key(skd_slice_load(module->named, i));
		if (!skd_table_insert(ctx, &module->naming, hash, (SKDUint32)i)) {
			return false;
		}
	}
	if (skd_table_find_key(&module->naming, skd_hash_key(type), index)) {
		return true;
	} else if (count >= module->capacity) {
		const SKDLength room = count != 0 ? count * 2 : 16;
		const SKDType** const grown =
			SKD_ALLOC_ARRAY(ctx, &module->arena.allocator, const SKDType*, room, false);
		if (!grown) {
			return false;
		}
		skd_memory_copy(grown, skd_slice_data(module->named), sizeof(const SKDType*) * count);
		module->named = skd_agg(SKDTypes){ grown, count };
		module->capacity = room;
	}
	skd_slice_store(module->named, count, type);
	module->named = skd_agg(SKDTypes){ skd_slice_data(module->named), count + 1 };
	*index = (SKDUint32)count;
	return skd_table_insert(ctx, &module->naming, skd_hash_key(type), *index);
}

SKDBool skd_ir_add_constants(SKDIRModule* module, SKDContext* ctx, const SKDIRGlobal* constants,
                             SKDLength count)
{
	const SKDAllocator* const allocator = &module->arena.allocator;
	const SKDLength first = skd_slice_length(module->globals);
	SKDIRGlobal** const grown = SKD_ALLOC_ARRAY(ctx, allocator, SKDIRGlobal*, first + count, false);
	SKDIRGlobal* const globals = SKD_ALLOC_ARRAY(ctx, allocator, SKDIRGlobal, count, true);
	if (!grown || !globals) {
		return false;
	}
	skd_memory_copy(grown, skd_slice_data(module->globals), sizeof(SKDIRGlobal*) * first);
	for (SKDLength i = 0; i < count; i++) {
		SKDIRGlobal* const global = &globals[i];
		global->symbol.type = constants[i].symbol.type;
		global->storage = SKD_IR_STORAGE_CONSTANT;
		global->symbol.linkage = SKD_IR_LINKAGE_INTERNAL;
		global->symbol.file = SKD_IR_FILE_NONE;
		grown[first + i] = global;
		if (!skd_slice_clone(ctx, &global->symbol.name, allocator, constants[i].symbol.name)
		 || !skd_slice_clone(ctx, &global->data, allocator, constants[i].data))
		{
			return false;
		}
	}
	module->globals = skd_agg(SKDIRGlobals){ grown, first + count };
	return true;
}

SKDBool skd_ir_fold_compare(SKDUint32 opcode, const SKDIROperand* pair, SKDIROperand* folded) {
	const SKDIROpcodeRow* const row = &SKD_IR_OPCODES[opcode];
	if (!(row->types & SKD_IR_TYPES_COMPARE) || skd_ir_is_typed(opcode) || !pair[0].literal
	 || !pair[1].literal)
	{
		return false;
	}
	const SKDBool wide = pair[0].wide || pair[1].wide;
	const SKDBool real = row->pick == 1u << SKD_SCALAR_KIND_FLOAT;
	const SKDScalarType scalar = {
		real ? SKD_SCALAR_KIND_FLOAT : SKD_SCALAR_KIND_UINT, wide ? 64u : 32u
	};
	const SKDVMKernel kernel = SKD_VM_KERNELS[skd_vm_kernel_of((SKDIROpcode)opcode, scalar)];
	SKDWord64 x[2];
	SKDWord32 result;
	for (SKDLength i = 0; i < 2; i++) {
		const SKDUint64 bits = (SKDUint64)(wide ? pair[i].high : 0) << 32 | pair[i].word;
		skd_const_store_bits(&x[i], scalar.bits / 8, bits);
	}
	kernel(0, &result, &x[0], &x[1], SKD_NULLPTR, SKD_NULLPTR);
	*folded = skd_ir_literal(result.u != 0);
	return true;
}
typedef SKDMap(SKDString, SKDUint32) SKDIROverloads;

// Overload numbers count earlier declarations with the same name. The first is printed bare. Later
// ones are printed with .1, .2, and so on.
static SKDBool skd_ir_number_overload(SKDContext* ctx, SKDIROverloads* latest, SKDString name,
                                      SKDUint32* overload)
{
	SKDUint32 found = 0;
	if (!skd_map_find(skd_string, latest, name, &found)) {
		*overload = 0;
		return skd_map_insert(ctx, skd_string, latest, name, 0u);
	}
	*overload = ++latest->values[found];
	return true;
}

static SKDBool skd_ir_number_overloads(SKDIRModule* module, SKDContext* ctx) {
	const SKDIRFunctions lists[2] = { module->functions, module->templates };
	SKDIROverloads latest;
	SKDBool ok = false;
	skd_acquire_scratch_map(ctx, &latest, 16);
	if (!latest.keys || !latest.values) {
		goto cleanup;
	}
	for (SKDLength j = 0; j < 2; j++) {
		for skd_slice_each(SKDIRFunction* const, fn, lists[j]) {
			SKDIRSymbol* const symbol = &(*fn)->symbol;
			if (!skd_ir_number_overload(ctx, &latest, symbol->name, &symbol->overload)) {
				goto cleanup;
			}
		}
		skd_map_clear(&latest);
	}
	for skd_slice_each(SKDIRGlobal* const, global, module->globals) {
		SKDIRSymbol* const symbol = &(*global)->symbol;
		if (!skd_ir_number_overload(ctx, &latest, symbol->name, &symbol->overload)) {
			goto cleanup;
		}
	}
	ok = true;
cleanup:
	skd_release_scratch_map(ctx, &latest);
	return ok;
}

#define SKD_IR_GUARDED(T, name, none, params, call) \
	T name params { \
		if (builder->status == SKD_STATUS_OK) { \
			T const result = call; \
			if (result) { \
				return result; \
			} \
			builder->status = SKD_STATUS_INVALID; \
		} \
		return none; \
	}

#define SKD_IR_GUARDED_OPERAND(name, params, call) \
	SKDIROperand name params { \
		if (builder->status == SKD_STATUS_OK) { \
			const SKDIROperand result = call; \
			if (!skd_ir_is_none(result)) { \
				return result; \
			} \
			builder->status = SKD_STATUS_INVALID; \
		} \
		return SKD_IR_NONE; \
	}

static SKDBool skd_ir_value_new(SKDIRBuilder* builder, const SKDType* type, SKDIRInst* inst,
                                SKDIRValue* value)
{
	SKDIRInsertion* const insertion = &builder->insertion;
	const SKDLength index = skd_vec_length(insertion->values);
	const SKDIRValueInfo info = { type, inst };
	*value = (SKDIRValue)index;
	if (index >= SKD_IR_VALUE_LIMIT) {
		return skd_raise(builder->ctx, SKD_STATUS_OOM);
	}
	return skd_vec_push(builder->ctx, insertion->values, info);
}

const SKDType* skd_ir_builder_value_type(const SKDIRBuilder* builder, SKDIRValue value) {
	return value == SKD_IR_VALUE_NONE ? &builder->none_type : builder->insertion.values[value].type;
}

// No defining instruction exists for parameters or none.
SKDIRInst* skd_ir_builder_def(const SKDIRBuilder* builder, SKDIRValue value) {
	return builder->status != SKD_STATUS_OK
		? (SKDIRInst*)builder->none
		: builder->insertion.values[value].def;
}

SKDIRBlock* skd_ir_builder_block(SKDIRBuilder* builder, SKDUint32 block) {
	return builder->status == SKD_STATUS_OK ? builder->insertion.blocks[block] : &builder->none_block;
}

SKDIRBlock* skd_ir_builder_current(SKDIRBuilder* builder) {
	SKDIRInsertion* const insertion = &builder->insertion;
	return builder->status == SKD_STATUS_OK
		? insertion->blocks[skd_vec_last(insertion->frames).current]
		: &builder->none_block;
}

SKDIRGlobal* skd_ir_builder_global(SKDIRBuilder* builder, SKDUint32 index) {
	return builder->status == SKD_STATUS_OK ? builder->globals[index] : &builder->none_global;
}

static void skd_ir_builder_update_module(SKDIRBuilder* builder) {
	SKDIRModule* const module = builder->module;
	module->functions = skd_agg(SKDIRFunctions){ builder->functions,
		skd_vec_length(builder->functions) };
	module->templates = skd_agg(SKDIRFunctions){ builder->templates,
		skd_vec_length(builder->templates) };
	module->globals = skd_agg(SKDIRGlobals){ builder->globals, skd_vec_length(builder->globals) };
	module->aliases = skd_agg(SKDIRAliases){ builder->aliases, skd_vec_length(builder->aliases) };
}

static SKDBool skd_ir_builder_adopt(SKDIRBuilder* builder, const SKDIRModule* module) {
	SKDContext* const ctx = builder->ctx;
	const SKDAllocator* const allocator = builder->allocator;
	return skd_vec_clone(ctx, builder->functions, allocator, module->functions)
	    && skd_vec_clone(ctx, builder->templates, allocator, module->templates)
	    && skd_vec_clone(ctx, builder->globals, allocator, module->globals)
	    && skd_vec_clone(ctx, builder->aliases, allocator, module->aliases);
}

void skd_ir_builder_init(SKDIRBuilder* builder, SKDIRModule* module, SKDContext* ctx) {
	skd_memory_fill(builder, 0, sizeof *builder);
	builder->module = module;
	builder->allocator = &module->arena.allocator;
	builder->ctx = ctx;
	builder->none_type = skd_type_void();
	builder->none[0] = SKD_IR_PHI | (SKDUint32)SKD_IR_LIMIT << SKD_IR_COUNT_SHIFT;
	if (!skd_ir_builder_adopt(builder, module)) {
		builder->status = SKD_STATUS_INVALID;
		return;
	}
	skd_ir_builder_update_module(builder);
}

static void skd_ir_builder_acquire(SKDIRBuilder* builder) {
	SKDContext* const ctx = builder->ctx;
	SKDIRInsertion* const insertion = &builder->insertion;
	if (insertion->values) {
		skd_vec_clear(insertion->callees);
		skd_table_clear(&insertion->loops);
		skd_vec_clear(insertion->frames);
		skd_vec_clear(insertion->insts);
		skd_vec_clear(insertion->allocas);
		skd_vec_clear(insertion->blocks);
		skd_vec_clear(insertion->values);
		return;
	}
	insertion->callees = skd_acquire_scratch_vec(ctx, SKDIRCallee, 8);
	insertion->loops = skd_acquire_scratch_table(ctx);
	insertion->frames = skd_acquire_scratch_vec(ctx, SKDIRFrame, 8);
	insertion->insts = skd_acquire_scratch_vec(ctx, SKDIRSlot, 64);
	insertion->allocas = skd_acquire_scratch_vec(ctx, SKDIRSlot, 8);
	insertion->blocks = skd_acquire_scratch_vec(ctx, SKDIRBlock*, 16);
	insertion->values = skd_acquire_scratch_vec(ctx, SKDIRValueInfo, 64);
}

static void skd_ir_builder_release(SKDIRBuilder* builder) {
	SKDContext* const ctx = builder->ctx;
	SKDIRInsertion* const insertion = &builder->insertion;
	skd_release_scratch_vec(ctx, insertion->values);
	skd_release_scratch_vec(ctx, insertion->blocks);
	skd_release_scratch_vec(ctx, insertion->allocas);
	skd_release_scratch_vec(ctx, insertion->insts);
	skd_release_scratch_vec(ctx, insertion->frames);
	skd_release_scratch_table(ctx, &insertion->loops);
	skd_release_scratch_vec(ctx, insertion->callees);
}

// Report the final status of the builder. Builds after a failure are no-ops that return none.
SKDStatus skd_ir_builder_finish(SKDIRBuilder* builder) {
	if (builder->status == SKD_STATUS_OK && !skd_ir_number_overloads(builder->module, builder->ctx)) {
		builder->status = SKD_STATUS_OOM;
	}
	return builder->status;
}

void skd_ir_builder_fini(SKDIRBuilder* builder) {
	skd_ir_builder_release(builder);
}

void skd_ir_builder_backup_insertion(SKDIRBuilder* builder, SKDIRInsertion* insertion) {
	*insertion = builder->insertion;
	skd_memory_fill(&builder->insertion, 0, sizeof builder->insertion);
}

void skd_ir_builder_restore_insertion(SKDIRBuilder* builder, const SKDIRInsertion* insertion) {
	skd_ir_builder_release(builder);
	builder->insertion = *insertion;
}

SKDLocation skd_ir_builder_locate(SKDIRBuilder* builder, SKDLocation location) {
	SKDIRInsertion* const insertion = &builder->insertion;
	const SKDLocation before = insertion->location;
	insertion->location = location;
	return before;
}

static SKDBool skd_ir_block_new(SKDIRBuilder* builder, SKDUint32* number) {
	SKDContext* const ctx = builder->ctx;
	SKDIRInsertion* const insertion = &builder->insertion;
	SKDIRBlock* const block = SKD_ALLOC(ctx, builder->allocator, SKDIRBlock, true);
	const SKDLength n_frames = skd_vec_length(insertion->frames);
	*number = (SKDUint32)skd_vec_length(insertion->blocks);
	if (!block) {
		return false;
	} else if (n_frames != 0) {
		block->fast = insertion->blocks[insertion->frames[n_frames - 1].current]->fast;
	}
	return skd_vec_push(ctx, insertion->blocks, block);
}

static SKDIRGlobal* skd_ir_global_add_(SKDIRBuilder* builder, const SKDIRGlobal* from,
                                       SKDString name, const SKDType* type)
{
	SKDIRGlobal* const global = SKD_ALLOC(builder->ctx, builder->allocator, SKDIRGlobal, true);
	if (!global) {
		return SKD_NULLPTR;
	}
	*global = *from;
	global->symbol.type = type;
	if (!skd_slice_clone(builder->ctx, &global->symbol.name, builder->allocator, name)
	 || !skd_vec_push(builder->ctx, builder->globals, global))
	{
		return SKD_NULLPTR;
	}
	skd_ir_builder_update_module(builder);
	return global;
}

static SKDIRFunction* skd_ir_function_add_(SKDIRBuilder* builder, const SKDIRFunction* from,
                                           SKDString name, const SKDType* type, SKDBool generic)
{
	SKDIRFunction* const function = SKD_ALLOC(builder->ctx, builder->allocator, SKDIRFunction, true);
	SKDVec(SKDIRFunction*)* const list = generic ? &builder->templates : &builder->functions;
	if (!function) {
		return SKD_NULLPTR;
	}
	*function = *from;
	function->symbol.type = type;
	if (!skd_slice_clone(builder->ctx, &function->symbol.name, builder->allocator, name)
	 || !skd_vec_push(builder->ctx, *list, function))
	{
		return SKD_NULLPTR;
	}
	skd_ir_builder_update_module(builder);
	return function;
}

void skd_ir_alias_add(SKDIRBuilder* builder, SKDString name, const SKDType* type, SKDUint32 file) {
	SKDIRAlias alias;
	skd_memory_fill(&alias, 0, sizeof alias);
	alias.symbol.type = type;
	alias.symbol.linkage = SKD_IR_LINKAGE_EXPORT;
	alias.symbol.file = file;
	if (builder->status != SKD_STATUS_OK) {
		return;
	} else if (!skd_slice_clone(builder->ctx, &alias.symbol.name, builder->allocator, name)
	        || !skd_vec_push(builder->ctx, builder->aliases, alias))
	{
		builder->status = SKD_STATUS_INVALID;
		return;
	}
	skd_ir_builder_update_module(builder);
}

static SKDIRGlobal* skd_ir_global_new_(SKDIRBuilder* builder, SKDString name, const SKDType* type,
                                       SKDIRStorage storage, SKDIRLinkage linkage,
                                       const SKDUint64* values, SKDLength count)
{
	SKDIRGlobal from;
	skd_memory_fill(&from, 0, sizeof from);
	from.storage = storage;
	from.symbol.linkage = linkage;
	from.symbol.file = SKD_IR_FILE_NONE;
	SKDIRGlobal* const global = skd_ir_global_add_(builder, &from, name, type);
	return global && skd_slice_new(builder->ctx, &global->data, builder->allocator, values, count)
		? global
		: SKD_NULLPTR;
}

SKD_IR_GUARDED(SKDIRGlobal*, skd_ir_global_declare, &builder->none_global,
	(SKDIRBuilder* builder, SKDString name, const SKDType* type, SKDIRStorage storage,
	 SKDIRLinkage linkage),
	skd_ir_global_new_(builder, name, type, storage, linkage, SKD_NULLPTR, 0))

SKD_IR_GUARDED(SKDIRGlobal*, skd_ir_constant_define, &builder->none_global,
	(SKDIRBuilder* builder, SKDString name, const SKDType* type, const SKDUint64* values,
	 SKDLength count),
	skd_ir_global_new_(builder, name, type, SKD_IR_STORAGE_CONSTANT, SKD_IR_LINKAGE_INTERNAL, values,
		count))

SKDIRGlobal* skd_ir_global_bind(SKDIRBuilder* builder, SKDString name, const SKDType* type,
                                SKDIRBinding binding)
{
	SKDIRGlobal* const global =
		skd_ir_global_declare(builder, name, type, SKD_IR_STORAGE_BOUND, SKD_IR_LINKAGE_INTERNAL);
	global->binding = binding;
	return global;
}

static SKDIRFunction* skd_ir_function_new_(SKDIRBuilder* builder, SKDString name,
                                           const SKDType* type, SKDIRLinkage linkage,
                                           SKDBool generic)
{
	SKDIRFunction from;
	skd_memory_fill(&from, 0, sizeof from);
	from.symbol.linkage = linkage;
	from.scope = SKD_IR_SCOPE_THREAD;
	from.stages = SKD_IR_STAGE_ALL;
	from.symbol.file = SKD_IR_FILE_NONE;
	from.template_id = SKD_IR_TEMPLATE_NONE;
	return skd_ir_function_add_(builder, &from, name, type, generic);
}

// Value 0 is reserved for none. The value parameters of a template are the values after it, then
// the parameters calls pass, and the body is block 0.
static SKDBool skd_ir_function_resume_(SKDIRBuilder* builder, SKDIRFunction* function) {
	SKDIRInsertion* const insertion = &builder->insertion;
	const SKDType* const type = function->symbol.type;
	const SKDTypes params = skd_type_params(type);
	const SKDArgs generics = skd_type_generics(type);
	const SKDIRFrame frame = { 0, 0, 0, 0 };
	SKDIRValue value = SKD_IR_VALUE_NONE;
	SKDUint32 body = 0;
	skd_ir_builder_acquire(builder);
	insertion->function = function;
	if (!skd_ir_value_new(builder, SKD_NULLPTR, SKD_NULLPTR, &value)) {
		return false;
	}
	for skd_slice_each(const SKDArg, generic, generics) {
		const SKDType* const param = generic->type;
		if (skd_type_is_constant(*generic)
		 && !skd_ir_value_new(builder, skd_type_param_type(param), SKD_NULLPTR, &value))
		{
			return false;
		}
	}
	for skd_slice_enumerate(i, params) {
		if (!skd_type_is_static(type, i)
		 && !skd_ir_value_new(builder, skd_slice_load(params, i), SKD_NULLPTR, &value))
		{
			return false;
		}
	}
	return skd_ir_block_new(builder, &body) && skd_vec_push(builder->ctx, insertion->frames, frame);
}

static SKDIRFunction* skd_ir_function_open_(SKDIRBuilder* builder, SKDString name,
                                            const SKDType* type, SKDIRLinkage linkage,
                                            SKDBool generic)
{
	SKDIRFunction* const function = skd_ir_function_new_(builder, name, type, linkage, generic);
	return function && skd_ir_function_resume_(builder, function) ? function : SKD_NULLPTR;
}

static SKDBool skd_ir_block_begin_(SKDIRBuilder* builder, SKDUint32 block) {
	SKDIRInsertion* const insertion = &builder->insertion;
	const SKDLength n = skd_vec_length(insertion->frames);
	const SKDUint32 outer = n != 0 ? insertion->frames[n - 1].loop : 0;
	SKDUint32 found = 0;
	const SKDUint32 loop = skd_table_find_key(&insertion->loops, block, &found) ? block : outer;
	const SKDIRFrame frame = { block, block, skd_vec_length(insertion->insts), loop };
	return skd_vec_push(builder->ctx, insertion->frames, frame);
}

static SKDBool skd_ir_block_close(SKDIRBuilder* builder, SKDIRFrame* frame) {
	SKDIRInsertion* const insertion = &builder->insertion;
	const SKDLength size = skd_vec_length(insertion->insts);
	if (frame->current == 0) {
		frame->start = size;
		return true;
	}
	SKDIRInsts* const insts = &insertion->blocks[frame->current]->insts;
	const SKDIRSlot* const slots = insertion->insts + frame->start;
	const SKDBool ok =
		skd_slice_new(builder->ctx, insts, builder->allocator, slots, size - frame->start);
	skd_vec_resize(builder->ctx, insertion->insts, frame->start);
	return ok;
}

static SKDBool skd_ir_block_end_(SKDIRBuilder* builder) {
	SKDIRFrame frame = skd_vec_pop(builder->insertion.frames);
	return skd_ir_block_close(builder, &frame);
}

static SKDBool skd_ir_body_close(SKDIRBuilder* builder) {
	SKDIRInsertion* const insertion = &builder->insertion;
	SKDIRInsts* const insts = &insertion->blocks[0]->insts;
	const SKDLength allocas = skd_vec_length(insertion->allocas);
	const SKDLength rest = skd_vec_length(insertion->insts);
	if (!skd_slice_new(builder->ctx, insts, builder->allocator, SKD_NULLPTR, allocas + rest)) {
		return false;
	}
	skd_memory_copy(skd_slice_data(*insts), insertion->allocas, sizeof(SKDIRSlot) * allocas);
	skd_memory_copy(skd_slice_addr(*insts, allocas), insertion->insts, sizeof(SKDIRSlot) * rest);
	skd_vec_clear(insertion->allocas);
	skd_vec_clear(insertion->insts);
	return true;
}

static SKDBool skd_ir_yield_empty_blocks(SKDIRBuilder* builder) {
	const SKDIRInsertion* const insertion = &builder->insertion;
	const SKDLocation before = skd_ir_builder_locate(builder, SKD_LOCATION_NONE);
	for (SKDLength n = skd_vec_length(insertion->blocks), i = 1; i < n; i++) {
		if (skd_slice_length(insertion->blocks[i]->insts) != 0) {
			continue;
		}
		skd_ir_block_begin(builder, (SKDUint32)i);
		skd_ir_build_terminator(builder, SKD_IR_YIELD, SKD_NULLPTR, 0);
		skd_ir_block_end(builder);
	}
	skd_ir_builder_locate(builder, before);
	return builder->status == SKD_STATUS_OK;
}

static SKDBool skd_ir_function_end_(SKDIRBuilder* builder) {
	SKDIRInsertion* const insertion = &builder->insertion;
	SKDIRFunction* const fn = insertion->function;
	const SKDType* const type = fn->symbol.type;
	const SKDLength params = skd_type_constants(type) + skd_type_arguments(type);
	const SKDAllocator* const allocator = builder->allocator;
	if (!skd_ir_block_end_(builder) || !skd_ir_body_close(builder)
	 || !skd_ir_yield_empty_blocks(builder)
	 || !skd_slice_clone(builder->ctx, &fn->values, allocator, skd_vec_slice(insertion->values))
	 || !skd_slice_clone(builder->ctx, &fn->blocks, allocator, skd_vec_slice(insertion->blocks))
	 || !skd_slice_clone(builder->ctx, &fn->callees, allocator, skd_vec_slice(insertion->callees))
	 || !skd_slice_new(builder->ctx, &fn->args, allocator, SKD_NULLPTR, params))
	{
		return false;
	}
	for (SKDLength i = 0; i < params; i++) {
		skd_slice_store(fn->args, i, (SKDIRValue)(i + 1));
	}
	insertion->function = SKD_NULLPTR;
	skd_ir_builder_release(builder);
	return true;
}

SKD_IR_GUARDED(SKDBool, skd_ir_function_resume, false,
	(SKDIRBuilder* builder, SKDIRFunction* function), skd_ir_function_resume_(builder, function))

SKD_IR_GUARDED(SKDBool, skd_ir_function_end, false, (SKDIRBuilder* builder),
	skd_ir_function_end_(builder))

SKD_IR_GUARDED(SKDBool, skd_ir_block_begin, false, (SKDIRBuilder* builder, SKDUint32 block),
	skd_ir_block_begin_(builder, block))

SKD_IR_GUARDED(SKDBool, skd_ir_block_end, false, (SKDIRBuilder* builder),
	skd_ir_block_end_(builder))

SKD_IR_GUARDED(SKDIRGlobal*, skd_ir_global_add, &builder->none_global,
	(SKDIRBuilder* builder, const SKDIRGlobal* from, SKDString name, const SKDType* type),
	skd_ir_global_add_(builder, from, name, type))

SKD_IR_GUARDED(SKDIRFunction*, skd_ir_function_add, &builder->none_function,
	(SKDIRBuilder* builder, const SKDIRFunction* from, SKDString name, const SKDType* type,
	 SKDBool generic),
	skd_ir_function_add_(builder, from, name, type, generic))

SKD_IR_GUARDED(SKDIRFunction*, skd_ir_function_declare, &builder->none_function,
	(SKDIRBuilder* builder, SKDString name, const SKDType* type, SKDBool generic),
	skd_ir_function_new_(builder, name, type, SKD_IR_LINKAGE_IMPORT, generic))

SKD_IR_GUARDED(SKDIRFunction*, skd_ir_function_begin, &builder->none_function,
	(SKDIRBuilder* builder, SKDString name, const SKDType* type, SKDIRLinkage linkage,
	 SKDBool generic),
	skd_ir_function_open_(builder, name, type, linkage, generic))

static SKDIRInst* skd_ir_build_(SKDIRBuilder* builder, SKDIROpcode opcode, SKDUint32 flags,
                                const SKDIROperand* operands, SKDUint32 count,
                                const SKDType* const* types, SKDUint32 results)
{
	SKDIRInsertion* const insertion = &builder->insertion;
	SKDContext* const ctx = builder->ctx;
	const SKDIRValue first = results != 0
		? (SKDIRValue)skd_vec_length(insertion->values)
		: SKD_IR_VALUE_NONE;
	SKDIRSlot** const into = opcode == SKD_IR_ALLOCA ? &insertion->allocas : &insertion->insts;
	SKDIRSlot slot = { SKD_NULLPTR, insertion->location };
	SKDIRValue value = SKD_IR_VALUE_NONE;
	if (!skd_ir_inst_new(ctx, builder->allocator, opcode, flags, first, operands, count, &slot.inst)
	 || !skd_vec_push(ctx, *into, slot))
	{
		return SKD_NULLPTR;
	}
	for (SKDUint32 i = 0; i < results; i++) {
		if (!skd_ir_value_new(builder, types[i], slot.inst, &value)) {
			return SKD_NULLPTR;
		}
	}
	return slot.inst;
}

SKD_IR_GUARDED(SKDIRInst*, skd_ir_build, (SKDIRInst*)builder->none,
	(SKDIRBuilder* builder, SKDIROpcode opcode, const SKDIROperand* operands, SKDUint32 count,
	 const SKDType* const* types, SKDUint32 results),
	skd_ir_build_(builder, opcode, 0, operands, count, types, results))

static SKDIROperand skd_ir_build_value_(SKDIRBuilder* builder, SKDIROpcode opcode,
                                        const SKDType* type, const SKDIROperand* operands,
                                        SKDUint32 count)
{
	SKDIROperand folded;
	if (count == 2 && skd_ir_fold_compare(opcode, operands, &folded)) {
		return folded;
	}
	const SKDIRInst* const inst = skd_ir_build_(builder, opcode, 0, operands, count, &type, 1);
	return inst ? skd_ir_value(skd_ir_result(inst)) : SKD_IR_NONE;
}
SKD_IR_GUARDED_OPERAND(skd_ir_build_value,
	(SKDIRBuilder* builder, SKDIROpcode opcode, const SKDType* type, const SKDIROperand* operands,
	 SKDUint32 count),
	skd_ir_build_value_(builder, opcode, type, operands, count))

SKDIROperand skd_ir_build_unary(SKDIRBuilder* builder, SKDIROpcode opcode, const SKDType* type,
                                SKDIROperand a)
{
	return skd_ir_build_value(builder, opcode, type, &a, 1);
}

SKDIROperand skd_ir_build_binary(SKDIRBuilder* builder, SKDIROpcode opcode, const SKDType* type,
                                 SKDIROperand a, SKDIROperand b)
{
	const SKDIROperand operands[2] = { a, b };
	return skd_ir_build_value(builder, opcode, type, operands, 2);
}

SKDIROperand skd_ir_build_ternary(SKDIRBuilder* builder, SKDIROpcode opcode, const SKDType* type,
                                  SKDIROperand a, SKDIROperand b, SKDIROperand c)
{
	const SKDIROperand operands[3] = { a, b, c };
	return skd_ir_build_value(builder, opcode, type, operands, 3);
}

static SKDIROperand skd_ir_build_cast_(SKDIRBuilder* builder, SKDIROpcode opcode,
                                       const SKDType* type, SKDIROperand value, const SKDType* from)
{
	SKDIROperand operands[2] = { skd_ir_literal(0), value };
	return skd_ir_name_type(builder->module, builder->ctx, from, &operands[0].word)
		? skd_ir_build_value_(builder, opcode, type, operands, 2)
		: SKD_IR_NONE;
}
SKD_IR_GUARDED_OPERAND(skd_ir_build_cast,
	(SKDIRBuilder* builder, SKDIROpcode opcode, const SKDType* type, SKDIROperand value,
	 const SKDType* from),
	skd_ir_build_cast_(builder, opcode, type, value, from))

SKDIROperand skd_ir_build_literal(SKDIRBuilder* builder, const SKDType* type, SKDUint64 imm) {
	return builder->status == SKD_STATUS_OK ? skd_ir_literal_of(type, imm) : SKD_IR_NONE;
}

static SKDIROperand skd_ir_build_scalar_(SKDIRBuilder* builder, SKDScalarKind kind, SKDUint32 bits,
                                         SKDUint64 imm)
{
	const SKDType* type = SKD_NULLPTR;
	if (!skd_type_intern(&builder->module->types, builder->ctx, skd_type_scalar(kind, bits), &type)) {
		return SKD_IR_NONE;
	}
	const SKDUint64 value = kind == SKD_SCALAR_KIND_FLOAT
		? skd_const_round(type, imm)
		: skd_const_normalize(type, imm);
	return skd_ir_literal_of(type, value);
}
static SKD_IR_GUARDED_OPERAND(skd_ir_build_scalar,
	(SKDIRBuilder* builder, SKDScalarKind kind, SKDUint32 bits, SKDUint64 imm),
	skd_ir_build_scalar_(builder, kind, bits, imm))
// Literal builders from skd_ir_build_b32 through skd_ir_build_f32, one per scalar type. Floats are
// rounded to the precision of the type, as literals in source are.
#define SKD(name, text, kind, bits, ctype, ...) \
	SKDIROperand \
	skd_ir_build_##text(SKDIRBuilder* builder, ctype number) { \
		const SKDUint64 imm = SKD_SCALAR_KIND_##kind == SKD_SCALAR_KIND_FLOAT \
			? skd_f32_bits((SKDFloat32)number) \
			: (SKDUint64)(SKDSint64)number; \
		return skd_ir_build_scalar(builder, SKD_SCALAR_KIND_##kind, bits, imm); \
	}
#include "tab/scalar.inl"

SKDIROperand skd_ir_build_number(SKDIRBuilder* builder, const SKDType* type, SKDSint64 number) {
	SKDIROperand lanes[4];
	if (type->kind != SKD_TYPE_KIND_VECTOR) {
		return skd_ir_build_literal(builder, type, skd_const_number(type, number));
	}
	const SKDType* const lane = *skd_slice_data(type->parts);
	const SKDLength count = skd_type_length(type);
	for (SKDLength i = 0; i < count; i++) {
		lanes[i] = skd_ir_build_literal(builder, lane, skd_const_number(lane, number));
	}
	return skd_ir_build_value(builder, SKD_IR_CONSTRUCT, type, lanes, (SKDUint32)count);
}

SKDIROperand skd_ir_build_convert(SKDIRBuilder* builder, SKDIROperand value, const SKDType* from,
                                  const SKDType* to)
{
	const SKDBool concrete = !skd_type_is_generic(from) && !skd_type_is_generic(to);
	const SKDBool truth = skd_type_scalar_of(from).kind == SKD_SCALAR_KIND_BOOL;
	const SKDBool test = skd_type_scalar_of(to).kind == SKD_SCALAR_KIND_BOOL;
	if (from == to) {
		return value;
	} else if (concrete && truth && !test) {
		// T(b) -> b ? 1 : 0
		const SKDType* wide = &SKD_TYPE_B32;
		if (from->kind == SKD_TYPE_KIND_VECTOR) {
			SKDTypeTable* const types = &builder->module->types;
			const SKDUint32 lanes = skd_type_lanes(from);
			skd_type_intern_vector(types, builder->ctx, SKD_TYPE_B32.as.scalar, lanes, &wide);
		}
		const SKDIROperand b = skd_ir_build_convert(builder, value, from, wide);
		const SKDIROperand one = skd_ir_build_number(builder, to, 1);
		const SKDIROperand zero = skd_ir_build_number(builder, to, 0);
		return skd_ir_build_ternary(builder, SKD_IR_SELECT, to, b, one, zero);
	} else if (skd_type_is_handle(from) || skd_type_is_handle(to)) {
		return skd_ir_build_cast(builder, SKD_IR_BITCAST, to, value, from);
	}
	return skd_ir_build_cast(builder, SKD_IR_CONVERT, to, value, from);
}

static SKDIROperand skd_ir_build_stored(SKDIRBuilder* builder, const SKDType* type,
                                        const SKDUint64* values, SKDLength* at)
{
	SKDTypeTable* const types = &builder->module->types;
	const SKDLength n_values = skd_const_count(type);
	const SKDIROperand global = skd_ir_literal((SKDUint32)skd_vec_length(builder->globals));
	const SKDType* reference = SKD_NULLPTR;
	skd_ir_constant_define(builder, SKD_STRING("folded"), type, values + *at, n_values);
	skd_type_intern_reference(types, builder->ctx, type, SKD_SPACE_CONSTANT, &reference);
	*at += n_values;
	const SKDIROperand address = skd_ir_build_value(builder, SKD_IR_GLOBAL, reference, &global, 1);
	return skd_ir_build_value(builder, SKD_IR_LOAD, type, &address, 1);
}

SKDIROperand skd_ir_build_folded(SKDIRBuilder* builder, const SKDType* type,
                                 const SKDUint64* values, SKDLength* at)
{
	if (skd_type_underlying(type)->kind == SKD_TYPE_KIND_SCALAR) {
		return skd_ir_build_literal(builder, type, values[(*at)++]);
	}
	const SKDLength count = skd_type_length(type);
	if (count > SKD_IR_LIMIT) {
		return skd_ir_build_stored(builder, type, values, at);
	}
	SKDArena* const scratch = skd_acquire_scratch(builder->ctx);
	SKDIROperand* const parts =
		SKD_ALLOC_ARRAY(builder->ctx, &scratch->allocator, SKDIROperand, count, false);
	for (SKDLength i = 0; i < count; i++) {
		parts[i] = skd_ir_build_folded(builder, skd_type_member(type, i), values, at);
	}
	const SKDIROperand value = skd_ir_build_value(builder, SKD_IR_CONSTRUCT, type, parts, count);
	skd_release_scratch(builder->ctx, scratch);
	return value;
}

static SKDIRInst* skd_ir_build_template_call_(SKDIRBuilder* builder, SKDUint32 template_id,
                                              const SKDType* callee, const SKDIROperand* operands,
                                              SKDUint32 count, const SKDType* const* types,
                                              SKDUint32 results)
{
	SKDIRInsertion* const insertion = &builder->insertion;
	const SKDIRCallee record = { template_id, callee };
	SKDIROperand values[SKD_IR_LIMIT];
	if (count >= SKD_IR_LIMIT || !skd_vec_push(builder->ctx, insertion->callees, record)) {
		return SKD_NULLPTR;
	}
	values[0] = skd_ir_literal((SKDUint32)skd_vec_length(insertion->callees) - 1);
	skd_memory_copy(values + 1, operands, sizeof(SKDIROperand) * count);
	return skd_ir_build_(builder, SKD_IR_CALL_CONST, 0, values, count + 1, types, results);
}
SKD_IR_GUARDED(SKDIRInst*, skd_ir_build_template_call, (SKDIRInst*)builder->none,
	(SKDIRBuilder* builder, SKDUint32 template_id, const SKDType* callee,
	 const SKDIROperand* operands, SKDUint32 count, const SKDType* const* types, SKDUint32 results),
	skd_ir_build_template_call_(builder, template_id, callee, operands, count, types, results))

static SKDUint32 skd_ir_build_arms(SKDIRBuilder* builder, SKDIROpcode opcode,
                                   SKDIROperand condition, SKDUint32 scope)
{
	SKDIROperand operands[3] = { condition, skd_ir_literal(0), skd_ir_literal(0) };
	return skd_ir_block_new(builder, &operands[1].word)
	    && skd_ir_block_new(builder, &operands[2].word)
	    && skd_ir_build_(builder, opcode, scope, operands, 3, SKD_NULLPTR, 0)
		? operands[1].word
		: 0;
}
SKD_IR_GUARDED(SKDUint32, skd_ir_build_if, 0,
	(SKDIRBuilder* builder, SKDIROperand condition, SKDIRScope scope),
	skd_ir_build_arms(builder, SKD_IR_IF, condition, scope))
SKD_IR_GUARDED(SKDUint32, skd_ir_build_if_const, 0,
	(SKDIRBuilder* builder, SKDIROperand condition),
	skd_ir_build_arms(builder, SKD_IR_IF_CONST, condition, 0))

static SKDUint32 skd_ir_build_loop_const_(SKDIRBuilder* builder) {
	SKDIROperand body = skd_ir_literal(0);
	return skd_ir_block_new(builder, &body.word)
	    && skd_ir_build_(builder, SKD_IR_LOOP_CONST, 0, &body, 1, SKD_NULLPTR, 0)
		? body.word
		: 0;
}
SKD_IR_GUARDED(SKDUint32, skd_ir_build_loop_const, 0, (SKDIRBuilder* builder),
	skd_ir_build_loop_const_(builder))

static SKDUint32 skd_ir_build_loop_(SKDIRBuilder* builder, SKDIRScope scope) {
	SKDIROperand body = skd_ir_literal(0);
	return skd_ir_block_new(builder, &body.word)
	    && skd_table_insert(builder->ctx, &builder->insertion.loops, body.word, body.word)
	    && skd_ir_build_(builder, SKD_IR_LOOP, scope, &body, 1, SKD_NULLPTR, 0)
		? body.word
		: 0;
}
SKD_IR_GUARDED(SKDUint32, skd_ir_build_loop, 0, (SKDIRBuilder* builder, SKDIRScope scope),
	skd_ir_build_loop_(builder, scope))

static SKDUint32 skd_ir_build_branch_(SKDIRBuilder* builder, SKDUint8 fast) {
	SKDIRInsertion* const insertion = &builder->insertion;
	SKDIRFrame* const frame = &skd_vec_last(insertion->frames);
	SKDIROperand next = skd_ir_literal(0);
	if (!skd_ir_block_new(builder, &next.word)
	 || !skd_ir_build_(builder, SKD_IR_BR, 0, &next, 1, SKD_NULLPTR, 0)
	 || !skd_ir_block_close(builder, frame))
	{
		return 0;
	}
	frame->current = next.word;
	insertion->blocks[next.word]->fast = fast;
	return next.word;
}
SKD_IR_GUARDED(SKDUint32, skd_ir_build_branch, 0, (SKDIRBuilder* builder, SKDUint8 fast),
	skd_ir_build_branch_(builder, fast))

// Find the innermost loop being built. Since PHI operands are matched to edges by number, breaks
// and continues are numbered in order within that loop.
static SKDIRBlock* skd_ir_builder_loop(SKDIRBuilder* builder) {
	SKDIRInsertion* const insertion = &builder->insertion;
	const SKDLength n = skd_vec_length(insertion->frames);
	const SKDUint32 loop = n != 0 ? insertion->frames[n - 1].loop : 0;
	if (loop) {
		return insertion->blocks[loop];
	}
	return builder->status == SKD_STATUS_OK ? SKD_NULLPTR : &builder->none_block;
}

void skd_ir_build_terminator(SKDIRBuilder* builder, SKDIROpcode opcode,
                             const SKDIROperand* operands, SKDUint32 count)
{
	SKDIRBlock* const body = skd_ir_builder_loop(builder);
	SKDIROperand edge = skd_ir_literal(0);
	if (opcode != SKD_IR_CONTINUE && opcode != SKD_IR_BREAK) {
		skd_ir_build(builder, opcode, operands, count, SKD_NULLPTR, 0);
		return;
	} else if (body && opcode == SKD_IR_CONTINUE) {
		edge.word = body->continues++;
	} else if (body) {
		edge.word = body->breaks++;
	}
	skd_ir_build(builder, opcode, &edge, 1, SKD_NULLPTR, 0);
}

// Build a break or continue with an explicit edge number, for passes that leave gaps in the
// numbering. The edge count of the loop is raised to cover it.
void skd_ir_build_edge(SKDIRBuilder* builder, SKDIROpcode opcode, SKDUint32 edge) {
	SKDIRBlock* const body = skd_ir_builder_loop(builder);
	SKDUint32* const count = opcode == SKD_IR_CONTINUE ? &body->continues : &body->breaks;
	const SKDIROperand operand = skd_ir_literal(edge);
	skd_ir_build(builder, opcode, &operand, 1, SKD_NULLPTR, 0);
	*count = SKD_MAX(edge + 1, *count);
}

const SKDString SKD_IR_STAGES[] = {
#define SKD(name, text, ...) SKD_STRING_INIT(text),
#include "tab/ir_stage.inl"
};

static const SKDString SKD_IR_CONTEXTS[] = {
#define SKD(name, text, ...) SKD_STRING_INIT(text),
#include "tab/ir_context.inl"
};

static const SKDString SKD_IR_CONTEXT_TYPES[] = {
#define SKD(name, text, type, ...) SKD_STRING_INIT(type),
#include "tab/ir_context.inl"
};

// Stages that read each context parameter, one bit per stage.
static const SKDUint8 SKD_IR_CONTEXT_STAGES[] = {
#define SKD(name, text, type, stages, ...) stages,
#include "tab/ir_context.inl"
};

static const SKDString SKD_IR_BUILTINS[] = {
#define SKD(name, text, ...) SKD_STRING_INIT(text),
#include "tab/ir_builtin.inl"
};

static const SKDString SKD_IR_BUILTIN_TYPES[] = {
#define SKD(name, text, type, ...) SKD_STRING_INIT(type),
#include "tab/ir_builtin.inl"
};

static const SKDUint8 SKD_IR_BUILTIN_LENGTHS[] = {
#define SKD(name, text, type, length, ...) length,
#include "tab/ir_builtin.inl"
};

// Stages that write each builtin, one bit per stage.
static const SKDUint8 SKD_IR_BUILTIN_STAGES[] = {
#define SKD(name, text, type, length, stages, ...) stages,
#include "tab/ir_builtin.inl"
};

static const SKDString SKD_IR_BINDS[] = {
#define SKD(name, text, ...) SKD_STRING_INIT(text),
#include "tab/ir_bind.inl"
};

static const SKDUint8 SKD_IR_BIND_STAGES[][2] = {
#define SKD(name, text, inputs, outputs, ...) { inputs, outputs },
#include "tab/ir_bind.inl"
};

static const SKDUint8 SKD_IR_BIND_SETS[] = {
#define SKD(name, text, inputs, outputs, set, ...) SKD_IR_SET_##set,
#include "tab/ir_bind.inl"
};

static const SKDUint8 SKD_IR_BIND_SPACES[] = {
#define SKD(name, text, inputs, outputs, set, space, ...) SKD_SPACE_##space,
#include "tab/ir_bind.inl"
};

static const SKDUint8 SKD_IR_BIND_LAYOUTS[] = {
#define SKD(name, text, inputs, outputs, set, space, layout) SKD_LAYOUT_##layout,
#include "tab/ir_bind.inl"
};

static const SKDString SKD_IR_DEPTHS[] = {
#define SKD(name, text, ir, ...) SKD_STRING_INIT(ir),
#include "tab/ir_depth.inl"
};

const SKDString SKD_IR_INTERPOLATES[] = {
#define SKD(name, text, ...) SKD_STRING_INIT(text),
#include "tab/ir_interpolate.inl"
};

SKDString skd_ir_stage_name(SKDIRStage stage) {
	return SKD_IR_STAGES[stage];
}

static const SKDString SKD_IR_INTRINSICS[] = {
#define SKD(name, text, constant) SKD_STRING_INIT(text),
#include "tab/intrinsic.inl"
};

static const SKDBool SKD_IR_INTRINSIC_CONSTANT[] = {
#define SKD(name, text, constant) constant,
#include "tab/intrinsic.inl"
};

SKDString skd_ir_intrinsic_name(SKDIRIntrinsic intrinsic) {
	return SKD_IR_INTRINSICS[intrinsic];
}

SKDBool skd_ir_intrinsic_is_constant(SKDIRIntrinsic intrinsic) {
	return SKD_IR_INTRINSIC_CONSTANT[intrinsic];
}

SKDUint64 skd_ir_intrinsic_value(SKDIRIntrinsic intrinsic, const SKDType* type) {
	if (intrinsic == SKD_IR_INTRINSIC_COUNT_OF) {
		const SKDBool fields = type->kind == SKD_TYPE_KIND_STRUCT || type->kind == SKD_TYPE_KIND_TUPLE;
		return fields ? 0 : skd_type_length(type);
	}
	return intrinsic == SKD_IR_INTRINSIC_SIZE_OF ? type->size : type->align;
}

static SKDBool skd_ir_spelled(SKDString want, const SKDType* type) {
	const SKDBool vector = type->kind == SKD_TYPE_KIND_VECTOR;
	const SKDString name = vector || type->kind == SKD_TYPE_KIND_SCALAR
		? skd_type_scalar_name(skd_type_scalar_of(type))
		: SKD_STRING("?");
	const SKDLength length = skd_string_length(name);
	return skd_string_length(want) == length + (vector ? 2u : 0u)
	    && skd_string_begins(want, name)
	    && (!vector || (skd_slice_load(want, length) == 'x'
	                 && skd_slice_load(want, length + 1) == '0' + skd_type_lanes(type)));
}

SKDString skd_ir_context_name(SKDIRContext context) {
	return SKD_IR_CONTEXTS[context];
}

SKDString skd_ir_context_type(SKDIRContext context) {
	return SKD_IR_CONTEXT_TYPES[context];
}

SKDUint8 skd_ir_context_stages(SKDIRContext context) {
	return (SKDUint8)(SKD_IR_CONTEXT_STAGES[context] << 1);
}

SKDBool skd_ir_context_typed(SKDIRContext context, const SKDType* type) {
	return skd_ir_spelled(SKD_IR_CONTEXT_TYPES[context], type);
}

SKDString skd_ir_builtin_name(SKDIRBuiltin builtin) {
	return SKD_IR_BUILTINS[builtin];
}

SKDString skd_ir_bind_name(SKDIRBind kind) {
	return SKD_IR_BINDS[kind];
}

SKDString skd_ir_builtin_type(SKDIRBuiltin builtin) {
	return SKD_IR_BUILTIN_TYPES[builtin];
}

SKDUint32 skd_ir_builtin_length(SKDIRBuiltin builtin) {
	return SKD_IR_BUILTIN_LENGTHS[builtin];
}

SKDBool skd_ir_builtin_typed(SKDIRBuiltin builtin, const SKDType* type) {
	const SKDUint32 most = SKD_IR_BUILTIN_LENGTHS[builtin];
	if (most == 0) {
		return skd_ir_spelled(SKD_IR_BUILTIN_TYPES[builtin], type);
	}
	return type->kind == SKD_TYPE_KIND_ARRAY && skd_type_length(type) - 1 < most
	    && skd_ir_spelled(SKD_IR_BUILTIN_TYPES[builtin], skd_type_elem(type));
}

SKDBool skd_ir_bind_is_buffer(SKDIRBind kind) {
	return kind == SKD_IR_BIND_STORAGE || kind == SKD_IR_BIND_CONSTANT || kind == SKD_IR_BIND_HEAP;
}

SKDIRSet skd_ir_bind_set(SKDIRBind kind) {
	return (SKDIRSet)SKD_IR_BIND_SETS[kind];
}

SKDSpace skd_ir_bind_space(SKDIRBind kind) {
	return (SKDSpace)SKD_IR_BIND_SPACES[kind];
}

SKDLayoutRule skd_ir_bind_layout(SKDIRBind kind) {
	return (SKDLayoutRule)SKD_IR_BIND_LAYOUTS[kind];
}

static SKDIRHandle skd_ir_handle_join(SKDIRHandle a, SKDIRHandle b) {
	if (a == SKD_IR_HANDLE_NONE || a == b) {
		return b;
	} else if (b == SKD_IR_HANDLE_NONE) {
		return a;
	}
	return a == SKD_IR_HANDLE_MIXED || b == SKD_IR_HANDLE_MIXED || a == SKD_IR_HANDLE_EXPLICIT
	    || b == SKD_IR_HANDLE_EXPLICIT
		? SKD_IR_HANDLE_MIXED
		: SKD_IR_HANDLE_IMPLICIT;
}

SKDIRValue skd_ir_handle_root(const SKDIRFunction* fn, SKDIRValue pointer) {
	const SKDIRInst* inst = skd_slice_addr(fn->values, pointer)->def;
	while (inst && skd_ir_opcode(inst) == SKD_IR_ACCESS) {
		pointer = skd_ir_index(inst, 0);
		inst = skd_slice_addr(fn->values, pointer)->def;
	}
	return pointer;
}

const SKDIRInst* skd_ir_image_source(const SKDIRFunction* fn, SKDIRValue image) {
	const SKDIRInst* source = skd_ir_value_def(fn, image);
	for (; source; source = skd_ir_value_def(fn, skd_ir_index(source, 0))) {
		const SKDIROpcode opcode = skd_ir_opcode(source);
		if (opcode != SKD_IR_LAYER && opcode != SKD_IR_ACCESS && opcode != SKD_IR_SAMPLED) {
			return source;
		}
	}
	return SKD_NULLPTR;
}

void skd_ir_mark_sample(const SKDIRFunction* fn, const SKDIRInst* inst, SKDUint8* marks) {
	const SKDIROpcode opcode = skd_ir_opcode(inst);
	const SKDIROpcode dense = skd_ir_dense(opcode);
	const SKDIRValue operand = skd_ir_index(inst, 0);
	const SKDType* const image = skd_ir_value_type(fn, operand);
	SKDUint8 mark;
	if (skd_ir_plain(dense) != dense) {
		mark = SKD_IR_SAMPLE_COMPARED;
	} else if (opcode == SKD_IR_IMGLOAD && image->as.image.kind != SKD_IMAGE_STORAGE) {
		mark = SKD_IR_SAMPLE_FETCHED;
	} else {
		return;
	}
	const SKDIRInst* const source = skd_ir_image_source(fn, operand);
	if (source && skd_ir_opcode(source) == SKD_IR_GLOBAL) {
		marks[skd_ir_index(source, 0)] |= mark;
	}
}

static SKDIRHandle skd_ir_result_handle(const SKDIRModule* module, const SKDIRFunction* fn,
                                        const SKDIRInst* inst, const SKDUint8* kinds)
{
	const SKDIROpcode opcode = skd_ir_opcode(inst);
	const SKDType* const type = skd_ir_value_type(fn, skd_ir_result(inst));
	SKDIRHandle handle = SKD_IR_HANDLE_NONE;
	switch (opcode) {
	case SKD_IR_GLOBAL: {
		const SKDIRGlobal* const global = skd_slice_load(module->globals, skd_ir_index(inst, 0));
		const SKDIRBind kind = (SKDIRBind)global->binding.kind;
		if (global->storage != SKD_IR_STORAGE_BOUND) {
			return SKD_IR_HANDLE_NONE;
		} else if (kind == SKD_IR_BIND_HEAP) {
			return SKD_IR_HANDLE_EXPLICIT;
		}
		return skd_ir_bind_is_handle(kind) ? SKD_IR_HANDLE_BOUND : SKD_IR_HANDLE_NONE;
	}
	case SKD_IR_ACCESS: case SKD_IR_SAMPLED: case SKD_IR_LAYER:
		return (SKDIRHandle)kinds[skd_ir_index(inst, 0)];
	case SKD_IR_LOAD: {
		const SKDIRValue pointer = skd_ir_index(inst, 0);
		const SKDIRInst* const root = skd_slice_addr(fn->values, skd_ir_handle_root(fn, pointer))->def;
		handle = (SKDIRHandle)kinds[pointer];
		if (handle != SKD_IR_HANDLE_NONE || !skd_type_handles(type)) {
			return handle;
		}
		return root && skd_ir_opcode(root) == SKD_IR_ALLOCA ? handle : SKD_IR_HANDLE_IMPLICIT;
	}
	case SKD_IR_BITCAST: case SKD_IR_CALL:
		return skd_type_handles(type) ? SKD_IR_HANDLE_IMPLICIT : SKD_IR_HANDLE_NONE;
	case SKD_IR_EXTRACT: case SKD_IR_INSERT: case SKD_IR_CONSTRUCT: case SKD_IR_SELECT:
	case SKD_IR_PHI:
		if (!skd_type_handles(type)) {
			return SKD_IR_HANDLE_NONE;
		}
		for skd_slice_enumerate(i, skd_ir_operands(inst)) {
			const SKDIROperand operand = skd_ir_operand(inst, i);
			if (!operand.literal && skd_type_handles(skd_ir_value_type(fn, operand.word))) {
				handle = skd_ir_handle_join(handle, (SKDIRHandle)kinds[operand.word]);
			}
		}
		return handle;
	default: return SKD_IR_HANDLE_NONE;
	}
}

void skd_ir_handles(const SKDIRModule* module, const SKDIRFunction* fn, SKDUint8* kinds) {
	SKDBool changed = true;
	skd_memory_fill(kinds, 0, skd_slice_length(fn->values));
	for skd_slice_each(const SKDIRValue, arg, fn->args) {
		const SKDType* const type = skd_ir_value_type(fn, *arg);
		kinds[*arg] = skd_type_handles(type) ? SKD_IR_HANDLE_IMPLICIT : SKD_IR_HANDLE_NONE;
	}
	while (changed) {
		changed = false;
		for skd_slice_each(SKDIRBlock* const, block, fn->blocks) {
			for skd_slice_each(const SKDIRSlot, slot, (*block)->insts) {
				const SKDIRInst* const inst = slot->inst;
				const SKDIRValue result = skd_ir_result(inst);
				SKDIRValue target = result;
				SKDIRHandle handle = SKD_IR_HANDLE_NONE;
				if (skd_ir_opcode(inst) == SKD_IR_STORE && !skd_ir_is_literal_at(inst, 1)) {
					target = skd_ir_handle_root(fn, skd_ir_index(inst, 0));
					const SKDIRInst* const root = skd_slice_addr(fn->values, target)->def;
					handle = root && skd_ir_opcode(root) == SKD_IR_ALLOCA
						? (SKDIRHandle)kinds[skd_ir_index(inst, 1)]
						: SKD_IR_HANDLE_NONE;
				} else if (result != SKD_IR_VALUE_NONE) {
					handle = skd_ir_result_handle(module, fn, inst, kinds);
				}
				if (target != SKD_IR_VALUE_NONE && handle != SKD_IR_HANDLE_NONE) {
					const SKDIRHandle join = skd_ir_handle_join((SKDIRHandle)kinds[target], handle);
					changed |= join != kinds[target];
					kinds[target] = (SKDUint8)join;
				}
			}
		}
	}
}

SKDIRBindCounts skd_ir_bind_counts(const SKDIRModule* module) {
	SKDIRBindCounts counts = { 0, 0, 0, 0, 0 };
	for skd_slice_each(SKDIRGlobal* const, elem, module->globals) {
		const SKDIRBinding binding = (*elem)->binding;
		const SKDUint64 next = (SKDUint64)binding.number + 1;
		if ((*elem)->storage != SKD_IR_STORAGE_BOUND) {
			continue;
		} else if (binding.kind == SKD_IR_BIND_CONSTANT || binding.kind == SKD_IR_BIND_HEAP) {
			counts.constants = SKD_MAX(counts.constants, next);
		} else if (binding.kind == SKD_IR_BIND_STORAGE) {
			counts.storage = SKD_MAX(counts.storage, next);
		} else if (binding.kind == SKD_IR_BIND_TEXTURE) {
			counts.textures = SKD_MAX(counts.textures, next);
		} else if (binding.kind == SKD_IR_BIND_IMAGE) {
			counts.images = SKD_MAX(counts.images, next);
		} else if (binding.kind == SKD_IR_BIND_SAMPLER) {
			counts.samplers = SKD_MAX(counts.samplers, next);
		}
	}
	return counts;
}

typedef struct SKDIRReach SKDIRReach;

struct SKDIRReach {
	const SKDIRModule* module;
	SKDUint8*          marks;
	SKDUint32*         stack;
	SKDLength          depth;
};

static SKDBool skd_ir_reach_inst(void* udata, SKDIRInst* inst) {
	SKDIRReach* const reach = (SKDIRReach*)udata;
	const SKDLength n_functions = skd_slice_length(reach->module->functions);
	const SKDIROpcode opcode = skd_ir_opcode(inst);
	if (opcode != SKD_IR_GLOBAL && !skd_ir_names_function(opcode)) {
		return true;
	}
	const SKDUint32 id = skd_ir_index(inst, 0);
	if (opcode == SKD_IR_GLOBAL) {
		reach->marks[n_functions + id] = 1;
	} else if (!reach->marks[id]) {
		reach->marks[id] = 1;
		reach->stack[reach->depth++] = id;
	}
	return true;
}

void skd_ir_reach(const SKDIRModule* module, const SKDIRFunction* fn, SKDUint8* marks,
                  SKDUint32* stack)
{
	SKDIRReach reach = { module, marks, stack, 0 };
	for skd_slice_enumerate(i, module->functions) {
		if (skd_slice_load(module->functions, i) != fn) {
			continue;
		}
		marks[i] = 1;
		stack[reach.depth++] = (SKDUint32)i;
	}
	while (reach.depth != 0) {
		const SKDIRFunction* const next = skd_slice_load(module->functions, stack[--reach.depth]);
		skd_ir_visit(next, skd_ir_body(next), skd_ir_reach_inst, &reach);
	}
}

SKDBool skd_ir_bind_takes(SKDIRBind kind, const SKDType* type) {
	if (type->kind == SKD_TYPE_KIND_IMAGE) {
		const SKDBool storage = type->as.image.kind == SKD_IMAGE_STORAGE;
		return kind == (storage ? SKD_IR_BIND_IMAGE : SKD_IR_BIND_TEXTURE);
	}
	return (type->kind == SKD_TYPE_KIND_SAMPLER && kind == SKD_IR_BIND_SAMPLER)
	    || (type->kind == SKD_TYPE_KIND_ACCELERATION && kind == SKD_IR_BIND_ACCELERATION);
}

SKDBool skd_ir_bind_allowed(SKDIRBind kind, SKDIRBuiltin builtin, SKDIRStage stage, SKDBool output)
{
	const SKDUint8 mask = kind != SKD_IR_BIND_BUILTIN
		? SKD_IR_BIND_STAGES[kind][output]
		: (output ? SKD_IR_BUILTIN_STAGES[builtin] : 0);
	return stage != SKD_IR_STAGE_NONE && (mask & (1u << (stage - 1))) != 0;
}

SKDBool skd_ir_bind_occupy(SKDContext* ctx, SKDTable* slots, SKDIRBind kind, SKDUint32 number,
                           const SKDType* type, SKDUint32 index, SKDUint32* other)
{
	const SKDBool located = kind == SKD_IR_BIND_ATTRIBUTE || kind == SKD_IR_BIND_LOCATION;
	const SKDUint64 key = kind == SKD_IR_BIND_HEAP ? SKD_IR_BIND_CONSTANT : kind;
	SKDUint64 n_slots = 1;
	if (located && type->kind == SKD_TYPE_KIND_MATRIX) {
		n_slots = skd_type_cols(type);
	} else if (located && skd_type_lanes(type) > 2 && skd_type_scalar_of(type).bits == 64) {
		n_slots = 2;
	}
	const SKDUint64 last = (SKDUint64)number + n_slots;
	for (SKDUint64 slot = number; slot < last; slot++) {
		if (skd_table_find_key(slots, slot << 8 | key, other)) {
			return false;
		}
		skd_table_insert(ctx, slots, slot << 8 | key, index);
	}
	return true;
}

SKDBool skd_ir_bind_find(SKDString name, SKDIRBind* kind, SKDIRBuiltin* builtin) {
	const SKDLength index = 1 + skd_string_search(SKD_IR_BINDS + 1, SKD_IR_BIND_BUILTIN - 1, name);
	if (index < SKD_IR_BIND_BUILTIN || skd_ir_builtin_find(name, builtin)) {
		*kind = (SKDIRBind)index;
		return true;
	}
	return false;
}

// Name lookups for skd_ir_stage_find and skd_ir_builtin_find. Search each table in order.
#define SKD_IR_FIND(kind, T, table, first) \
	SKDBool \
	skd_ir_##kind##_find(SKDString name, T* found) { \
		const SKDLength count = SKD_COUNTOF(table) - first; \
		const SKDLength index = skd_string_search(table + first, count, name) + first; \
		if (index == SKD_COUNTOF(table)) { \
			return false; \
		} \
		*found = (T)index; \
		return true; \
	}
SKD_IR_FIND(stage, SKDIRStage, SKD_IR_STAGES, 1)
SKD_IR_FIND(builtin, SKDIRBuiltin, SKD_IR_BUILTINS, 0)
#undef SKD_IR_FIND

static void skd_ir_print_binding(SKDStream* stream, SKDIRBinding binding) {
	const SKDString kind = SKD_IR_BINDS[binding.kind];
	if (binding.kind == SKD_IR_BIND_BUILTIN) {
		skd_fmt(stream, "{} {}", kind, skd_ir_builtin_name((SKDIRBuiltin)binding.number));
	} else if (binding.kind != SKD_IR_BIND_NONE) {
		skd_fmt(stream, "{} {}", kind, binding.number);
	}
	if (binding.index != 0) {
		skd_fmt(stream, " index {}", binding.index);
	}
	if (binding.kind == SKD_IR_BIND_LOCATION && binding.interpolate != SKD_IR_INTERPOLATE_SMOOTH) {
		skd_fmt(stream, " {}", SKD_IR_INTERPOLATES[binding.interpolate]);
	}
}

static const SKDString SKD_IR_STORAGES[] = {
#define SKD(name, text) SKD_STRING_INIT(text),
#include "tab/ir_storage.inl"
};

static const SKDString SKD_IR_LINKAGES[] = {
#define SKD(name, text) SKD_STRING_INIT(text),
#include "tab/ir_linkage.inl"
};

static const SKDString SKD_IR_SCOPES[] = {
#define SKD(name, text, ...) SKD_STRING_INIT(text),
#include "tab/ir_scope.inl"
};

SKDString skd_ir_scope_name(SKDIRScope scope) {
	return SKD_IR_SCOPES[scope];
}

static void skd_ir_print_value(SKDStream* stream, const SKDIRPrinter* printer, SKDIRValue value) {
	if (value != SKD_IR_VALUE_NONE && value <= printer->constants) {
		skd_fmt(stream, "%k{}", value - 1);
	} else {
		skd_fmt(stream, "%r{}", value);
	}
}

static void skd_ir_print_values(SKDStream* stream, const SKDIRPrinter* printer,
                                const SKDIRValue* values, SKDIRValue first, SKDLength count)
{
	for (SKDLength i = 0; i < count; i++) {
		skd_stream_print(stream, i == 0 ? SKD_STRING("") : SKD_STRING(", "));
		skd_ir_print_value(stream, printer, values ? values[i] : first + (SKDIRValue)i);
	}
}

static void skd_ir_print_next(SKDStream* stream, SKDUint32* printed) {
	skd_stream_print(stream, *printed == 0 ? SKD_STRING(" ") : SKD_STRING(", "));
	*printed += 1;
}

static SKDBool skd_ir_print_imm(SKDStream* stream, const SKDType* type, SKDUint64 imm) {
	if (type->kind == SKD_TYPE_KIND_PARAM) {
		const SKDType shown = skd_type_kinds(type) == 1u << SKD_SCALAR_KIND_FLOAT
			? skd_type_scalar(SKD_SCALAR_KIND_FLOAT, 32)
			: skd_type_scalar(SKD_SCALAR_KIND_SINT, 64);
		return skd_ir_print_imm(stream, &shown, skd_const_instantiate(imm, type, &shown));
	} else if (type->kind == SKD_TYPE_KIND_ENUM) {
		return skd_fmt(stream, "{}", (SKDSint64)imm);
	} else if (type->kind == SKD_TYPE_KIND_DOMAIN) {
		return skd_ir_print_imm(stream, skd_type_underlying(type), imm);
	}
	switch (type->as.scalar.kind) {
	case SKD_SCALAR_KIND_BOOL:  return skd_fmt(stream, "{}", (SKDBool)(imm != 0));
	case SKD_SCALAR_KIND_SINT:  return skd_fmt(stream, "{}", (SKDSint64)imm);
	case SKD_SCALAR_KIND_UINT:  return skd_fmt(stream, "{}", imm);
	case SKD_SCALAR_KIND_FLOAT: {
		// Print whole numbers below 2^53 with ".0" and everything else in hex to stay exact.
		const SKDFloat64 value = skd_f32_from_bits((SKDUint32)imm);
		const SKDBool negative = skd_f32_sign((SKDUint32)imm) != 0;
		const SKDFloat64 size = negative ? -value : value;
		if (size < skd_f64_pow2(SKD_F64_MANTISSA + 1) && size == (SKDFloat64)(SKDUint64)size) {
			const SKDString sign = negative ? SKD_STRING("-") : SKD_STRING("");
			return skd_fmt(stream, "{}{}.0", sign, (SKDUint64)size);
		}
		return skd_fmt(stream, "{:a}", value);
	}
	}
	return false;
}

static void skd_ir_print_name(SKDStream* stream, SKDString name, SKDUint32 overload) {
	skd_fmt(stream, "@{}", name);
	if (overload != 0) {
		skd_fmt(stream, ".{}", overload);
	}
}

// Print vectors and matrices one lane at a time as scalars and aggregates element by element.
static void skd_ir_print_slots(SKDStream* stream, const SKDType* type, const SKDUint64* data,
                               SKDLength* offset)
{
	if (skd_type_underlying(type)->kind == SKD_TYPE_KIND_SCALAR) {
		skd_stream_print(stream, *offset ? SKD_STRING(", $") : SKD_STRING(" $"));
		skd_ir_print_imm(stream, type, data[(*offset)++]);
	}
	for (SKDLength n = skd_type_length(type), i = 0; i < n; i++) {
		skd_ir_print_slots(stream, skd_type_member(type, i), data, offset);
	}
}

static SKDLength skd_ir_print_lead(const SKDIRPrinter* printer, const SKDIRInst* inst,
                                   SKDIRTargets targets, SKDUint32* printed)
{
	SKDStream* const stream = printer->stream;
	const SKDUint32 opcode = skd_ir_opcode(inst);
	const SKDIRValues operands = skd_ir_operands(inst);
	if (opcode == SKD_IR_CALL || opcode == SKD_IR_GLOBAL || opcode == SKD_IR_INPUT) {
		const SKDUint32 index = *skd_slice_data(operands);
		skd_ir_print_next(stream, printed);
		if (skd_ir_names_function(opcode)) {
			const SKDIRFunction* const fn = skd_slice_load(printer->module->functions, index);
			skd_ir_print_name(stream, fn->symbol.name, fn->symbol.overload);
		} else if (opcode == SKD_IR_GLOBAL) {
			const SKDIRGlobal* const global = skd_slice_load(printer->module->globals, index);
			skd_ir_print_name(stream, global->symbol.name, global->symbol.overload);
		} else {
			skd_stream_print(stream, skd_ir_context_name((SKDIRContext)index));
		}
		return 1;
	} else if (opcode == SKD_IR_YIELD || opcode == SKD_IR_BREAK || opcode == SKD_IR_CONTINUE) {
		const SKDUint32 target = opcode == SKD_IR_YIELD
			? targets.join
			: (opcode == SKD_IR_BREAK ? targets.exit : targets.body);
		skd_ir_print_next(stream, printed);
		skd_fmt(stream, "%bb{}", target);
		return 0;
	} else if (opcode == SKD_IR_BR) {
		skd_ir_print_next(stream, printed);
		skd_fmt(stream, "%bb{}", printer->next);
		return 1;
	} else if (opcode == SKD_IR_CALL_CONST) {
		const SKDUint32 called = *skd_slice_data(operands);
		const SKDIRCallee callee = skd_slice_load(printer->function->callees, called);
		skd_ir_print_next(stream, printed);
		if (callee.template_id == SKD_IR_TEMPLATE_NONE) {
			skd_type_print(stream, callee.type);
			return 1;
		}
		const SKDIRFunction* const fn = skd_slice_load(printer->module->templates, callee.template_id);
		skd_ir_print_name(stream, fn->symbol.name, fn->symbol.overload);
		skd_type_print_generics(stream, skd_type_generics(callee.type));
		return 1;
	} else if (opcode == SKD_IR_PICK_CONST) {
		skd_ir_print_next(stream, printed);
		skd_stream_print(stream, skd_operator_name((SKDOperator)*skd_slice_data(operands)));
		return 1;
	}
	return skd_ir_is_typed(opcode);
}

static void skd_ir_print_inst(const SKDIRPrinter* printer, const SKDIRInst* inst,
                              SKDIRTargets targets, const SKDUint32* labels)
{
	SKDStream* const stream = printer->stream;
	const SKDIROpcode opcode = skd_ir_opcode(inst);
	const SKDIRValues operands = skd_ir_operands(inst);
	const SKDIRValue result = skd_ir_result(inst);
	const SKDUint32 results = skd_ir_result_count(printer->module, printer->function, inst);
	const SKDUint32 blocks = skd_ir_opcode_blocks(opcode);
	const SKDLength end = skd_slice_length(operands) - blocks - (opcode == SKD_IR_SHUFFLE);
	const SKDUint32 flags = skd_ir_flags(inst);
	SKDUint32 printed = 0;
	skd_stream_print_char(stream, '\t');
	if (results != 0) {
		skd_ir_print_values(stream, printer, SKD_NULLPTR, result, results);
		skd_stream_print(stream, SKD_STRING(" = "));
	}
	skd_stream_print(stream, skd_ir_opcode_name(opcode));
	if (blocks != 0 && skd_ir_opcode_phase(opcode) != SKD_IR_PHASE_CONST
	 && flags != SKD_IR_SCOPE_SIMDGROUP)
	{
		skd_fmt(stream, ".{}", SKD_IR_SCOPES[flags]);
	}
	for (SKDLength i = skd_ir_print_lead(printer, inst, targets, &printed); i < end; i++) {
		skd_ir_print_next(stream, &printed);
		if (skd_ir_is_literal_at(inst, i)) {
			const SKDIRLiteral literal =
				skd_ir_operand_literal(printer->module, printer->function, inst, i);
			skd_stream_print_char(stream, '$');
			skd_ir_print_imm(stream, literal.type, literal.imm);
		} else {
			skd_ir_print_value(stream, printer, skd_slice_load(operands, i));
		}
	}
	for (SKDUint32 n = blocks, i = 0; i < n; i++) {
		skd_ir_print_next(stream, &printed);
		skd_fmt(stream, "%bb{}", labels[i]);
	}
	if (opcode == SKD_IR_SHUFFLE) {
		const SKDType* const type = skd_ir_value_type(printer->function, result);
		skd_ir_print_next(stream, &printed);
		skd_stream_print_char(stream, '$');
		// Two bits of the mask per lane, starting from the lowest bits for the first lane.
		for (SKDUint32 n = skd_type_lanes(type), i = 0; i < n; i++) {
			skd_stream_print_char(stream, "xyzw"[(skd_slice_load(operands, 1) >> (i * 2)) & 3]);
		}
	}
	skd_stream_print_char(stream, '\n');
}

// Count the labels of a block and the blocks it branches to. Each if or loop inside them needs one
// more label for the code after it, on top of the labels of the arms.
static SKDUint32 skd_ir_count_labels(const SKDIRFunction* fn, const SKDIRBlock* block) {
	SKDUint32 count = 0;
	for (; block; block = skd_ir_next(fn, block)) {
		count++;
		for skd_slice_each(const SKDIRSlot, elem, block->insts) {
			const SKDIRInst* const inst = elem->inst;
			const SKDUint32 arms = skd_ir_opcode_blocks(skd_ir_opcode(inst));
			for (SKDUint32 j = 0; j < arms; j++) {
				count += skd_ir_count_labels(fn, skd_ir_block(fn, inst, j));
			}
			count += arms != 0;
		}
	}
	return count;
}

// Print the label of a block with the arguments and fast-math flags. Labels after an if or loop
// continue the block before them and show its flags without the arguments.
static void skd_ir_print_header(SKDIRPrinter* printer, const SKDIRBlock* block, SKDBool entry) {
	SKDStream* const stream = printer->stream;
	const SKDUint32 fast = block->fast;
	const SKDIRValues args = printer->function->args;
	skd_fmt(stream, "%bb{}", printer->next++);
	if (entry && block == skd_ir_body(printer->function) && skd_slice_length(args) != 0) {
		skd_stream_print_char(stream, '(');
		skd_ir_print_values(stream, printer, skd_slice_data(args), 0, skd_slice_length(args));
		skd_stream_print_char(stream, ')');
	}
	for (SKDUint32 n = SKD_IR_FAST_COUNT, i = 0; i < n; i++) {
		if (!(fast >> i & 1u)) {
			continue;
		}
		const SKDString prefix = fast & ((1u << i) - 1u) ? SKD_STRING(", ") : SKD_STRING(" fast(");
		skd_fmt(stream, "{}{}", prefix, skd_ir_fast_name((SKDIRFastBit)i));
	}
	if (fast != 0) {
		skd_stream_print_char(stream, ')');
	}
	skd_stream_print(stream, SKD_STRING(":\n"));
}

static void skd_ir_print_block(SKDIRPrinter* printer, const SKDIRBlock* block,
                               SKDIRTargets targets);

static void skd_ir_print_nest(SKDIRPrinter* printer, const SKDIRBlock* block, const SKDIRInst* inst,
                              SKDIRTargets targets)
{
	const SKDIRFunction* const fn = printer->function;
	const SKDIROpcode opcode = skd_ir_opcode(inst);
	const SKDUint32 blocks = skd_ir_opcode_blocks(opcode);
	SKDUint32 labels[2] = { 0, 0 };
	SKDUint32 label = printer->next;
	SKDIRTargets inner = targets;
	// Labels used by each arm are counted before anything is printed. Arms and the label after them
	// can then be numbered up front.
	for (SKDUint32 i = 0; i < blocks; i++) {
		labels[i] = label;
		label += skd_ir_count_labels(fn, skd_ir_block(fn, inst, i));
	}
	skd_ir_print_inst(printer, inst, targets, labels);
	if (skd_ir_is_if(opcode) || opcode == SKD_IR_LOOP_CONST) {
		inner.join = label;
	} else {
		inner.body = labels[0];
		inner.exit = label;
	}
	for (SKDUint32 i = 0; i < blocks; i++) {
		skd_ir_print_block(printer, skd_ir_block(fn, inst, i), inner);
	}
	skd_ir_print_header(printer, block, false);
}

static void skd_ir_print_block(SKDIRPrinter* printer, const SKDIRBlock* block, SKDIRTargets targets)
{
	for (; block; block = skd_ir_next(printer->function, block)) {
		skd_ir_print_header(printer, block, true);
		for skd_slice_each(const SKDIRSlot, elem, block->insts) {
			const SKDIRInst* const inst = elem->inst;
			if (skd_ir_opcode_blocks(skd_ir_opcode(inst)) != 0) {
				skd_ir_print_nest(printer, block, inst, targets);
			} else {
				skd_ir_print_inst(printer, inst, targets, SKD_NULLPTR);
			}
		}
	}
}

static void skd_ir_print_file(SKDStream* stream, SKDUint32 file) {
	if (file != SKD_IR_FILE_NONE) {
		skd_fmt(stream, " file {}", file);
	}
}

static void skd_ir_print_function(SKDStream* stream, const SKDIRModule* module,
                                  const SKDIRFunction* function, SKDString keyword)
{
	const SKDTypes params = skd_type_params(function->symbol.type);
	const SKDIRBindings outputs = function->outputs;
	const SKDUint32* const size = function->workgroup;
	const SKDIRDepth depth = skd_ir_depth(function);
	const SKDIRBlock* const body = skd_ir_body(function);
	const SKDUint32 stages = function->stages;
	skd_fmt(stream, "{} ", keyword);
	skd_ir_print_name(stream, function->symbol.name, function->symbol.overload);
	const SKDType* const type = function->instance ? function->instance : function->symbol.type;
	skd_type_print_generics(stream, skd_type_generics(type));
	skd_stream_print_char(stream, '(');
	for skd_slice_enumerate(i, params) {
		const SKDBool constant = skd_type_is_const_param_at(function->symbol.type, i);
		skd_stream_print(stream, i == 0 ? SKD_STRING("") : SKD_STRING(", "));
		if (i < skd_slice_length(function->inputs)) {
			skd_ir_print_binding(stream, skd_slice_load(function->inputs, i));
			skd_stream_print_char(stream, ' ');
		}
		skd_stream_print(stream, constant ? SKD_STRING("const ") : SKD_STRING(""));
		skd_type_print(stream, skd_slice_load(params, i));
	}
	skd_fmt(stream, ") -> {}", skd_type_result(function->symbol.type));
	for skd_slice_enumerate(i, outputs) {
		skd_stream_print(stream, i == 0 ? SKD_STRING(" [") : SKD_STRING(", "));
		skd_ir_print_binding(stream, skd_slice_load(outputs, i));
	}
	if (skd_slice_length(outputs) != 0) {
		skd_stream_print_char(stream, ']');
	}
	skd_fmt(stream, " {}", SKD_IR_LINKAGES[function->symbol.linkage]);
	if (function->method) {
		skd_stream_print(stream, SKD_STRING(" method"));
	}
	if (function->stage != SKD_IR_STAGE_NONE) {
		skd_fmt(stream, " {}", skd_ir_stage_name((SKDIRStage)function->stage));
	}
	if (function->stage == SKD_IR_STAGE_COMPUTE) {
		skd_fmt(stream, " {} {} {}", size[0], size[1], size[2]);
	}
	if (function->modes & SKD_IR_MODE_EARLY_DEPTH) {
		skd_stream_print(stream, SKD_STRING(" early_depth_test"));
	}
	if (depth != SKD_IR_DEPTH_ANY) {
		skd_fmt(stream, " {}", SKD_IR_DEPTHS[depth]);
	}
	if (function->inlining != SKD_IR_INLINE_AUTO) {
		const SKDString inlining = function->inlining == SKD_IR_INLINE_ALWAYS
			? SKD_STRING(" inline")
			: SKD_STRING(" noinline");
		skd_stream_print(stream, inlining);
	}
	if (function->scope != SKD_IR_SCOPE_THREAD) {
		skd_fmt(stream, " {}", SKD_IR_SCOPES[function->scope]);
	}
	for (SKDUint32 n = SKD_IR_STAGE_COUNT, i = 1; i < n; i++) {
		if (stages == SKD_IR_STAGE_ALL || !(stages >> i & 1u)) {
			continue;
		}
		const SKDString prefix = stages & ((1u << i) - 2u) ? SKD_STRING(",") : SKD_STRING(" for ");
		skd_fmt(stream, "{}{}", prefix, skd_ir_stage_name((SKDIRStage)i));
	}
	if (function->opcode != SKD_IR_NOP) {
		skd_fmt(stream, " opcode {}", (SKDUint32)function->opcode);
	}
	if (function->intrinsic != SKD_IR_INTRINSIC_NONE) {
		skd_fmt(stream, " intrinsic {}", skd_ir_intrinsic_name((SKDIRIntrinsic)function->intrinsic));
	}
	skd_ir_print_file(stream, function->symbol.file);
	skd_stream_print_char(stream, '\n');
	if (body) {
		const SKDLength constants = skd_type_constants(function->symbol.type);
		SKDIRPrinter printer = { stream, module, function, 0, constants };
		skd_ir_print_block(&printer, body, skd_agg(SKDIRTargets){ 0, 0, 0 });
	}
}

static void skd_ir_print_alias(SKDStream* stream, const SKDIRAlias* alias) {
	const SKDType* const type = alias->symbol.type;
	skd_fmt(stream, "type {} = ", alias->symbol.name);
	if (type->kind == SKD_TYPE_KIND_STRUCT) {
		SKDUint32 builtin = 0;
		skd_fmt(stream, "struct {} {{", type);
		for (SKDLength n = skd_type_length(type), i = 0; i < n; i++) {
			const SKDString comma = i ? SKD_STRING(",") : SKD_STRING("");
			const SKDType* const part = skd_slice_load(type->parts, i);
			skd_stream_print(stream, comma);
			if (skd_type_input(type, i, &builtin)) {
				skd_fmt(stream, " [[context({})]]", builtin);
			}
			skd_fmt(stream, " {}: {}", type->as.structure.names[i], part);
		}
		skd_stream_print(stream, SKD_STRING(" }"));
	} else if (type->kind == SKD_TYPE_KIND_ENUM) {
		const SKDEnums enums = type->as.enumeration.enums;
		skd_fmt(stream, "enum {} : {} {{", type, *skd_slice_data(type->parts));
		for skd_slice_enumerate(i, enums) {
			const SKDString comma = i ? SKD_STRING(",") : SKD_STRING("");
			const SKDEnumerator* const enumerator = skd_slice_addr(enums, i);
			skd_fmt(stream, "{} {} = {}", comma, enumerator->name, enumerator->value);
		}
		skd_stream_print(stream, SKD_STRING(" }"));
	} else if (type->kind == SKD_TYPE_KIND_DOMAIN) {
		const SKDType* const underlying = *skd_slice_data(type->parts);
		const SKDRanges ranges = type->as.domain.ranges;
		skd_fmt(stream, "domain {} : {} {{", type, underlying);
		for skd_slice_enumerate(i, ranges) {
			const SKDRange range = skd_slice_load(ranges, i);
			skd_stream_print(stream, i ? SKD_STRING(", ") : SKD_STRING(" "));
			skd_ir_print_imm(stream, underlying, range.low);
			if (skd_type_domain_compare(underlying->as.scalar, range.low, range.high) < 0) {
				skd_stream_print(stream, SKD_STRING("..="));
				skd_ir_print_imm(stream, underlying, range.high);
			}
		}
		skd_stream_print(stream, SKD_STRING(" }"));
	} else {
		skd_type_print(stream, type);
	}
	skd_ir_print_file(stream, alias->symbol.file);
	skd_stream_print_char(stream, '\n');
}

void skd_ir_print(SKDStream* stream, const SKDIRModule* module) {
	const SKDBool header = skd_string_length(module->name) != 0
	                    || skd_slice_length(module->imports) != 0
	                    || skd_slice_length(module->aliases) != 0
	                    || skd_slice_length(module->files) != 0;
	if (skd_string_length(module->name) != 0) {
		skd_fmt(stream, "module {}\n", module->name);
	}
	for (SKDLength n = skd_slice_length(module->files), i = 0; i < n; i++) {
		const SKDIRFile* const file = skd_slice_addr(module->files, i);
		skd_fmt(stream, "file {} \"{}\" \"{}\" ", i, file->name, file->path);
		for (SKDLength m = sizeof file->hash.bytes, j = 0; j < m; j++) {
			skd_stream_print_base(stream, file->hash.bytes[j], 16, 2);
		}
		skd_stream_print_char(stream, '\n');
	}
	for (SKDLength n = skd_slice_length(module->imports), i = 0; i < n; i++) {
		skd_fmt(stream, "import {}\n", skd_slice_load(module->imports, i));
	}
	for skd_slice_each(const SKDIRAlias, elem, module->aliases) {
		skd_ir_print_alias(stream, elem);
	}
	if (header && (skd_slice_length(module->globals) || skd_slice_length(module->functions))) {
		skd_stream_print_char(stream, '\n');
	}
	for (SKDLength n = skd_slice_length(module->globals), i = 0; i < n; i++) {
		const SKDIRGlobal* const global = skd_slice_load(module->globals, i);
		SKDLength offset = 0;
		skd_stream_print(stream, SKD_STRING("global "));
		skd_ir_print_name(stream, global->symbol.name, global->symbol.overload);
		skd_fmt(stream, ": {} {} ", global->symbol.type, SKD_IR_STORAGES[global->storage]);
		if (global->storage == SKD_IR_STORAGE_BOUND) {
			skd_ir_print_binding(stream, global->binding);
			skd_stream_print_char(stream, ' ');
		}
		skd_stream_print(stream, SKD_IR_LINKAGES[global->symbol.linkage]);
		skd_ir_print_file(stream, global->symbol.file);
		if (skd_slice_length(global->data) != 0) {
			skd_stream_print(stream, SKD_STRING(" ="));
			skd_ir_print_slots(stream, global->symbol.type, skd_slice_data(global->data), &offset);
		}
		skd_stream_print_char(stream, '\n');
	}
	const SKDIRFunctions lists[2] = { module->functions, module->templates };
	const SKDString kinds[2] = { SKD_STRING_INIT("fn"), SKD_STRING_INIT("template") };
	SKDBool gap = skd_slice_length(module->globals) != 0;
	for (SKDLength k = 0; k < 2; k++) {
		for (SKDLength n = skd_slice_length(lists[k]), i = 0; i < n; i++, gap = true) {
			if (gap) {
				skd_stream_print_char(stream, '\n');
			}
			skd_ir_print_function(stream, module, skd_slice_load(lists[k], i), kinds[k]);
		}
	}
}

struct SKDIREdit {
	SKDIRBlock* block;
	SKDIRSlot   slot;
	SKDLength   index;
};

static SKDBool skd_ir_edit_check(SKDIREditor* editor, SKDBool ok) {
	if (!ok) {
		editor->status = SKD_STATUS_OOM;
	}
	return editor->status == SKD_STATUS_OK;
}

void skd_ir_editor_init(SKDIREditor* editor, SKDIRModule* module, SKDContext* ctx) {
	skd_memory_fill(editor, 0, sizeof *editor);
	editor->module = module;
	editor->ctx = ctx;
	editor->none_type = skd_type_void();
	editor->none_info.type = &editor->none_type;
	editor->none_info.def = (SKDIRInst*)editor->none;
	editor->infos = skd_acquire_scratch_vec(ctx, SKDIRValueInfo, 64);
	editor->edits = skd_acquire_scratch_vec(ctx, SKDIREdit, 64);
	editor->status = editor->infos && editor->edits ? SKD_STATUS_OK : SKD_STATUS_OOM;
}

void skd_ir_editor_fini(SKDIREditor* editor) {
	skd_release_scratch_vec(editor->ctx, editor->edits);
	skd_release_scratch_vec(editor->ctx, editor->infos);
}

void skd_ir_edit_begin(SKDIREditor* editor, SKDIRFunction* function) {
	editor->function = function;
	editor->values = skd_slice_length(function->values);
	editor->capacity = skd_slice_length(function->blocks);
	skd_vec_clear(editor->infos);
	skd_vec_clear(editor->edits);
}

const SKDIRValueInfo* skd_ir_edit_info(const SKDIREditor* editor, SKDIRValue value) {
	// New values are numbered after the existing values of the function. They are stored in infos
	// until appended at the end.
	if (value < editor->values) {
		return skd_slice_addr(editor->function->values, value);
	} else if (value - editor->values < skd_vec_length(editor->infos)) {
		return &editor->infos[value - editor->values];
	}
	return &editor->none_info;
}

const SKDType* skd_ir_edit_type(const SKDIREditor* editor, SKDIRValue value) {
	return value == SKD_IR_VALUE_NONE ? SKD_NULLPTR : skd_ir_edit_info(editor, value)->type;
}

static const SKDType* skd_ir_edit_type_of(const void* editor, SKDIRValue value) {
	return skd_ir_edit_type((const SKDIREditor*)editor, value);
}

const SKDType* skd_ir_edit_operand_type(const SKDIREditor* editor, const SKDIRInst* inst,
                                        SKDLength index)
{
	const SKDIRModule* const module = editor->module;
	const SKDIRFunction* const fn = editor->function;
	return skd_ir_position_type(module, fn, skd_ir_edit_type_of, editor, inst, index);
}

SKDIRValue skd_ir_edit_reserve(SKDIREditor* editor, SKDLength count) {
	const SKDLength added = skd_vec_length(editor->infos);
	const SKDBool fits = (SKDUint64)editor->values + added + count <= SKD_IR_VALUE_LIMIT;
	if (editor->status != SKD_STATUS_OK) {
		return SKD_IR_VALUE_NONE;
	}
	const SKDBool ok = fits && skd_vec_resize(editor->ctx, editor->infos, added + count);
	return skd_ir_edit_check(editor, ok) ? (SKDIRValue)(editor->values + added) : SKD_IR_VALUE_NONE;
}

void skd_ir_edit_define(SKDIREditor* editor, SKDIRValue value, const SKDType* type, SKDIRInst* inst)
{
	if (editor->status != SKD_STATUS_OK) {
		return;
	}
	editor->infos[value - editor->values] = skd_agg(SKDIRValueInfo){ type, inst };
}

SKDIRBlock* skd_ir_edit_block(SKDIREditor* editor, const SKDIRSlot* slots, SKDLength count,
                              SKDUint32* index)
{
	SKDContext* const ctx = editor->ctx;
	SKDIRBlocks* const blocks = &editor->function->blocks;
	const SKDAllocator* const allocator = &editor->module->arena.allocator;
	const SKDLength length = skd_slice_length(*blocks);
	const SKDBool full = length == editor->capacity;
	const SKDLength room = 2 * editor->capacity + 8;
	*index = 0;
	if (editor->status != SKD_STATUS_OK) {
		return &editor->none_block;
	}
	SKDIRBlock* const block = SKD_ALLOC(ctx, allocator, SKDIRBlock, true);
	SKDIRBlock** const buffer = full
		? SKD_ALLOC_ARRAY(ctx, allocator, SKDIRBlock*, room, false)
		: skd_slice_data(*blocks);
	if (!block || !buffer || !skd_slice_new(ctx, &block->insts, allocator, slots, count)) {
		editor->status = SKD_STATUS_OOM;
		return &editor->none_block;
	} else if (full) {
		skd_memory_copy(buffer, skd_slice_data(*blocks), sizeof(SKDIRBlock*) * length);
		editor->capacity = room;
	}
	*index = (SKDUint32)length;
	*blocks = skd_agg(SKDIRBlocks){ buffer, length + 1 };
	skd_slice_store(*blocks, length, block);
	return block;
}

SKDIRInst* skd_ir_edit_new(SKDIREditor* editor, SKDUint32 opcode, SKDUint32 flags,
                           SKDIRValue result, const SKDIROperand* operands, SKDUint32 count)
{
	const SKDAllocator* const allocator = &editor->module->arena.allocator;
	SKDIRInst* inst = SKD_NULLPTR;
	if (editor->status != SKD_STATUS_OK) {
		return (SKDIRInst*)editor->none;
	}
	const SKDBool ok =
		skd_ir_inst_new(editor->ctx, allocator, opcode, flags, result, operands, count, &inst);
	return skd_ir_edit_check(editor, ok) ? inst : (SKDIRInst*)editor->none;
}

void skd_ir_edit_build(SKDIREditor* editor, SKDIRBlock* block, SKDLength index, SKDIROpcode opcode,
                       const SKDType* const* types, SKDUint32 results, const SKDIROperand* operands,
                       SKDUint32 count, SKDIRValue* values)
{
	const SKDIRValue first = skd_ir_edit_reserve(editor, results);
	const SKDIRValue result = first * (results != 0);
	SKDIRInst* const inst = skd_ir_edit_new(editor, opcode, 0, result, operands, count);
	for (SKDLength i = 0; i < results; i++) {
		values[i] = editor->status == SKD_STATUS_OK ? first + (SKDIRValue)i : SKD_IR_VALUE_NONE;
		skd_ir_edit_define(editor, values[i], types[i], inst);
	}
	if (editor->status != SKD_STATUS_OK) {
		return;
	}
	const SKDLocation location = index < skd_slice_length(block->insts)
		? skd_slice_addr(block->insts, index)->location
		: SKD_LOCATION_NONE;
	const SKDIREdit edit = { block, { inst, location }, index };
	skd_ir_edit_check(editor, skd_vec_push(editor->ctx, editor->edits, edit));
}

SKDIRValue skd_ir_edit_insert(SKDIREditor* editor, SKDIRBlock* block, SKDLength index,
                              SKDIROpcode opcode, const SKDType* type, const SKDIROperand* operands,
                              SKDUint32 count)
{
	SKDIRValue value = SKD_IR_VALUE_NONE;
	skd_ir_edit_build(editor, block, index, opcode, &type, 1, operands, count, &value);
	return value;
}

static SKDSint32 skd_ir_edit_compare(const void* udata, const void* a, const void* b) {
	const SKDIREdit* const left = (const SKDIREdit*)a;
	const SKDIREdit* const right = (const SKDIREdit*)b;
	const SKDAddress x = (SKDAddress)left->block;
	const SKDAddress y = (SKDAddress)right->block;
	(void)udata;
	// Blocks can be in any order as long as the edits for each block are grouped together.
	return x != y ? SKD_COMPARE(x, y) : SKD_COMPARE(left->index, right->index);
}

static SKDBool skd_ir_edit_sort(SKDIREditor* editor) {
	const SKDLength count = skd_vec_length(editor->edits);
	SKDArena* const scratch = skd_acquire_scratch(editor->ctx);
	SKDIREdit* const spare = scratch
		? SKD_ALLOC_ARRAY(editor->ctx, &scratch->allocator, SKDIREdit, count, false)
		: SKD_NULLPTR;
	const SKDBool ok = skd_ir_edit_check(editor, spare);
	if (ok) {
		skd_sort(editor->edits, spare, count, sizeof *spare, skd_ir_edit_compare, SKD_NULLPTR);
	}
	skd_release_scratch(editor->ctx, scratch);
	return ok;
}

void skd_ir_edit_end(SKDIREditor* editor) {
	SKDContext* const ctx = editor->ctx;
	const SKDAllocator* const allocator = &editor->module->arena.allocator;
	const SKDLength count = skd_vec_length(editor->edits);
	SKDIRValueInfos* const values = &editor->function->values;
	SKDLength start = 0;
	if (editor->status != SKD_STATUS_OK) {
		return;
	}
	const SKDBool appended = skd_slice_append(ctx, values, allocator, editor->infos);
	if (!skd_ir_edit_check(editor, appended) || !skd_ir_edit_sort(editor)) {
		return;
	}
	for (SKDLength i = 1; i <= count; i++) {
		if (i != count && editor->edits[i].block == editor->edits[start].block) {
			continue;
		}
		const SKDIREdit* const edits = editor->edits + start;
		const SKDLength added = i - start;
		SKDIRBlock* const block = edits[0].block;
		const SKDIRInsts old = block->insts;
		const SKDLength size = skd_slice_length(old) + added;
		SKDIRInsts grown;
		SKDLength next = 0, at = 0;
		if (!skd_ir_edit_check(editor, skd_slice_new(ctx, &grown, allocator, SKD_NULLPTR, size))) {
			return;
		}
		// Edits at an index are inserted before the instruction at that index.
		for skd_slice_each(SKDIRSlot, elem, grown) {
			*elem = next < added && edits[next].index == at
				? edits[next++].slot
				: skd_slice_load(old, at++);
		}
		block->insts = grown;
		start = i;
	}
	editor->values = skd_slice_length(editor->function->values);
	skd_vec_clear(editor->infos);
	skd_vec_clear(editor->edits);
}
