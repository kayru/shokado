#include "skd_ir_verify.h"
#include "skd_ir_eval.h"
#include "skd_context.h"
#include "skd_fmt.h"
#include "skd_math.h"
#include "skd_system.h"
#include "skd_table.h"
#include "skd_type.h"
#include "skd_ir.h"
#include "skd_const.h"

typedef struct SKDIRVerify       SKDIRVerify;
typedef struct SKDIRVerifyOwners SKDIRVerifyOwners;

enum SKDIRVerifyVisit {
	SKD_IR_VERIFY_NEW, SKD_IR_VERIFY_OPEN, SKD_IR_VERIFY_DONE
};

struct SKDIRVerifyOwners {
	const SKDIRBlock* body;
	const SKDIRInst*  owner;
	SKDIRInsts        joins; // after the innermost if
	SKDLength         arm;   // index of the current arm in the innermost if
	SKDIRInsts        exits; // after the innermost loop
	SKDBitset*        edges;
	SKDLength         depth; // in ifs and loops
	SKDUint32         region;
	const SKDIRInst*  loop_const;
};

struct SKDIRVerify {
	SKDContext*                     ctx;
	SKDIRModule*                    module;
	const SKDIRFunction*            function;
	SKDString                       owner;    // function or global being verified, for reports
	SKDMap(const SKDType*, SKDBool) types;    // done when checked, backed by a scratch arena of the context
	SKDSet(SKDString)               nominals; // backed by a scratch arena of the context
	SKDSet(SKDString)               imports;  // module names imported, backed by a scratch arena of the context
	const SKDAllocator*             allocator;
	SKDBitset                       defined;  // for the function being checked, backed by a scratch arena of the context
	SKDBitset                       ever;     // every value defined so far, backed by the same arena as defined
	SKDBitset                       owned;    // blocks some if or loop names, backed by the same arena as defined
	SKDBitset                       reached;  // blocks walked, backed by the same arena as defined
	SKDBitset                       constant;
	SKDVec(SKDIRValue)              scope;    // backed by a scratch arena of the context
	SKDVec(SKDUint32)               calls;
	SKDVec(SKDLength)               starts;
	SKDVec(SKDArg)                  bindings; // backed by a scratch arena of the context
	SKDSet(const SKDType*)          scoped;   // backed by a scratch arena of the context
	SKDTable                        slots;
	SKDBool                         generic;
	SKDBool                         has_const_ops;
};

static void skd_ir_verify_block(SKDIRVerify* verify, const SKDIRBlock* block,
                                SKDIRVerifyOwners owners);

static SKDString skd_ir_verify_label(const SKDIRInst* inst) {
	if (!inst) {
		return SKD_STRING("parameters");
	} else if (skd_ir_opcode(inst) >= SKD_IR_OPCODE_COUNT) {
		return SKD_STRING("instruction");
	}
	return skd_ir_opcode_name(skd_ir_opcode(inst));
}

static void skd_ir_verify_report_(SKDIRVerify* verify, SKDString subject, SKDString message,
                                  SKDIRValue value)
{
	SKDContext* const ctx = verify->ctx;
	const SKDDiagnostic diag = skd_diagnostic_bare(SKD_STATUS_INVALID);
	const SKDString owner = verify->owner;
	if (value != SKD_IR_VALUE_NONE) {
		skd_report(ctx, diag, "in @{}, {}: {} %r{}", owner, subject, message, value);
	} else {
		skd_report(ctx, diag, "in @{}, {}: {}", owner, subject, message);
	}
	skd_raise(ctx, SKD_STATUS_INVALID);
}

#define skd_ir_verify_report_at(verify, subject, message, value) \
	skd_ir_verify_report_((verify), SKD_STRING(subject), SKD_STRING(message), (value))
#define skd_ir_verify_report(verify, subject, message) \
	skd_ir_verify_report_at((verify), subject, message, SKD_IR_VALUE_NONE)
#define skd_ir_verify_fail_at(verify, inst, message, value) \
	skd_ir_verify_report_((verify), skd_ir_verify_label(inst), SKD_STRING(message), (value))
#define skd_ir_verify_fail(verify, inst, message) \
	skd_ir_verify_fail_at((verify), (inst), message, SKD_IR_VALUE_NONE)

static void skd_ir_verify_encodings(SKDIRVerify* verify) {
	const SKDIRBlocks blocks = verify->function->blocks;
	for skd_slice_each(SKDIRBlock* const, elem, blocks) {
		const SKDIRInsts insts = (*elem)->insts;
		for skd_slice_each(const SKDIRSlot, slot, insts) {
			const SKDIRInst* const inst = slot->inst;
			const SKDUint32 word = inst->word;
			const SKDUint32 opcode = word & SKD_IR_OPCODE_MASK;
			const SKDLength count = word >> SKD_IR_COUNT_SHIFT;
			const SKDLength masks = skd_ir_masks(word);
			const SKDUint32* const mask = &inst->word + 1;
			const SKDLength spare = masks * 32 - (count - 4);
			const SKDUint32 arms = opcode == SKD_IR_BR ? 1 : skd_ir_opcode_blocks((SKDIROpcode)opcode);
			const SKDUint32* const numbers = skd_slice_end(skd_ir_operands(inst)) - arms;
			SKDUint32 marked = 0;
			if (opcode >= SKD_IR_OPCODE_COUNT) {
				skd_ir_verify_fail(verify, inst, "has no such opcode");
			}
			verify->has_const_ops |= skd_ir_opcode_phase(opcode) == SKD_IR_PHASE_CONST;
			for (SKDLength i = 0; i < masks; i++) {
				marked |= mask[i];
			}
			if ((word & SKD_IR_MORE) != 0
			 && (count <= 4 || marked == 0 || (spare != 0 && mask[masks - 1] >> (32 - spare) != 0)))
			{
				skd_ir_verify_fail(verify, inst, "has masks that mark nothing or operands it lacks");
			} else if ((word & SKD_IR_WIDE) != 0 && (word & SKD_IR_MARKS) == 0) {
				skd_ir_verify_fail(verify, inst, "is wide without a literal");
			} else if (count < SKD_IR_OPCODES[opcode].least || count > SKD_IR_OPCODES[opcode].most) {
				skd_ir_verify_fail(verify, inst, "has operands or results its opcode does not allow");
			}
			for (SKDLength i = 0; i < count; i++) {
				if (skd_ir_is_fixed(opcode, i) && !skd_ir_is_literal_at(inst, i)) {
					skd_ir_verify_fail(verify, inst, "has a value where only a literal can be");
				}
			}
			for (SKDUint32 i = 0; i < arms; i++) {
				const SKDUint32 block_id = numbers[i];
				if (block_id == 0 || block_id >= skd_slice_length(blocks)
				 || skd_bitset_test(&verify->owned, block_id))
				{
					skd_ir_verify_fail(verify, inst,
						"names a block that doesn't exist, is the body, or another instruction names");
				}
				skd_bitset_mark(&verify->owned, block_id);
			}
		}
	}
}

static void skd_ir_verify_define(SKDIRVerify* verify, const SKDIRInst* owner, SKDIRValue value) {
	const SKDIRValueInfos table = verify->function->values;
	if (value == SKD_IR_VALUE_NONE || value >= skd_slice_length(table)
	 || skd_bitset_test(&verify->defined, value))
	{
		skd_ir_verify_fail_at(verify, owner,
			"defines a value that is out of range or already defined,", value);
	} else if (skd_slice_addr(table, value)->def != owner) {
		skd_ir_verify_fail_at(verify, owner,
			"defines a value whose record names another instruction,", value);
	}
	skd_vec_push(verify->ctx, verify->scope, value);
	skd_bitset_mark(&verify->defined, value);
	skd_bitset_mark(&verify->ever, value);
}

static void skd_ir_verify_defines(SKDIRVerify* verify, const SKDIRInst* inst) {
	const SKDIRValue first = skd_ir_result(inst);
	const SKDUint32 count = skd_ir_result_count(verify->module, verify->function, inst);
	if (count == 0 && first != SKD_IR_VALUE_NONE) {
		skd_ir_verify_fail(verify, inst, "has a result but its callee returns nothing");
	}
	for (SKDUint32 i = 0; i < count; i++) {
		skd_ir_verify_define(verify, inst, first + i);
	}
}

static SKDBool skd_ir_verify_reaches(const SKDIRVerify* verify, SKDIRValue value) {
	return value != SKD_IR_VALUE_NONE && value < skd_slice_length(verify->function->values)
	    && skd_bitset_test(&verify->defined, value);
}

static void skd_ir_verify_uses(SKDIRVerify* verify, const SKDIRInst* inst) {
	const SKDIRValues operands = skd_ir_operands(inst);
	// PHI operands are checked at the incoming edges instead.
	const SKDBool phi = skd_ir_opcode(inst) == SKD_IR_PHI;
	for (SKDLength n = phi ? 0 : skd_slice_length(operands), i = 0; i < n; i++) {
		const SKDIRValue value = skd_slice_load(operands, i);
		if (!skd_ir_is_literal_at(inst, i) && !skd_ir_verify_reaches(verify, value)) {
			skd_ir_verify_fail_at(verify, inst, "uses a value that isn't defined here,", value);
		}
	}
}

// Check that every PHI operand is defined where the corresponding edge leaves.
static void skd_ir_verify_edge(SKDIRVerify* verify, const SKDIRInst* jump, SKDIRInsts phis,
                               SKDLength edge)
{
	for skd_slice_each(const SKDIRSlot, elem, phis) {
		const SKDIRInst* const phi = elem->inst;
		const SKDIRValues operands = skd_ir_operands(phi);
		const SKDBool present = edge < skd_slice_length(operands);
		const SKDIRValue value = present ? skd_slice_load(operands, edge) : SKD_IR_VALUE_NONE;
		if ((!present || !skd_ir_is_literal_at(phi, edge)) && !skd_ir_verify_reaches(verify, value)) {
			skd_ir_verify_fail_at(verify, jump, "leaves a phi without a defined value,", value);
		}
	}
}

static void skd_ir_verify_mark_edge(SKDIRVerify* verify, const SKDIRInst* inst, SKDBitset* edges,
                                    SKDUint32 n_edges, SKDLength edge)
{
	if (skd_ir_index(inst, 0) >= n_edges) {
		skd_ir_verify_fail(verify, inst, "has an edge its loop never numbered");
	} else if (skd_bitset_test(edges, edge)) {
		skd_ir_verify_fail(verify, inst, "has an edge another jump of its loop has");
	}
	skd_bitset_mark(edges, edge);
}

static void skd_ir_verify_jump(SKDIRVerify* verify, const SKDIRInst* inst, SKDIRVerifyOwners owners)
{
	const SKDIROpcode opcode = skd_ir_opcode(inst);
	const SKDBool yield = opcode == SKD_IR_YIELD;
	const SKDIRBlock* const body = owners.body;
	if (!yield && opcode != SKD_IR_CONTINUE && opcode != SKD_IR_BREAK) {
		return;
	} else if (yield && skd_slice_data(owners.joins)) {
		skd_ir_verify_edge(verify, inst, owners.joins, owners.arm);
		return;
	} else if (yield || !body) {
		skd_ir_verify_fail(verify, inst, "has nothing to jump to");
	}
	const SKDUint32 index = skd_ir_index(inst, 0);
	// PHIs at the top of the body are given the entry edge first, then one edge per continue.
	if (opcode == SKD_IR_CONTINUE) {
		const SKDIRInsts heads = { skd_slice_data(body->insts), skd_ir_count_phis(body, 0) };
		skd_ir_verify_mark_edge(verify, inst, owners.edges, body->continues, index);
		skd_ir_verify_edge(verify, inst, heads, index + 1);
	} else {
		skd_ir_verify_mark_edge(verify, inst, owners.edges, body->breaks, body->continues + index);
		skd_ir_verify_edge(verify, inst, owners.exits, index);
	}
}

static void skd_ir_verify_index(SKDIRVerify* verify, const SKDIRInst* inst, SKDUint32 region) {
	SKDContext* const ctx = verify->ctx;
	const SKDIRModule* const module = verify->module;
	const SKDIROpcode opcode = skd_ir_opcode(inst);
	const SKDIRValues operands = skd_ir_operands(inst);
	const SKDUint32 idx = skd_slice_length(operands) != 0 ? *skd_slice_data(operands) : 0;
	const SKDLength n_functions = skd_slice_length(module->functions);
	if (opcode == SKD_IR_GLOBAL && idx >= skd_slice_length(module->globals)) {
		skd_ir_verify_fail(verify, inst, "refers to a global that doesn't exist");
	} else if (opcode == SKD_IR_GLOBAL
	        && skd_slice_load(module->globals, idx)->storage == SKD_IR_STORAGE_BOUND)
	{
		skd_vec_push(ctx, verify->calls, (SKDUint32)n_functions + idx);
	}
	if (opcode == SKD_IR_INPUT && idx >= SKD_IR_CONTEXT_COUNT) {
		skd_ir_verify_fail(verify, inst, "reads a context parameter that doesn't exist");
	} else if (opcode == SKD_IR_INPUT
	        && (verify->function->stages & ~skd_ir_context_stages((SKDIRContext)idx)) != 0)
	{
		skd_ir_verify_fail(verify, inst, "reads a context parameter from stages that do not have it");
	} else if ((verify->function->stages & ~skd_ir_opcode_stages(opcode)) != 0) {
		skd_ir_verify_fail(verify, inst, "is used from stages that do not have it");
	} else if (skd_ir_is_typed(opcode) && idx >= skd_slice_length(module->named)) {
		skd_ir_verify_fail(verify, inst, "names a type that doesn't exist");
	} else if (skd_ir_flags(inst) > (skd_ir_opcode_blocks(opcode) != 0) * SKD_IR_SCOPE_THREAD) {
		skd_ir_verify_fail(verify, inst, "has flags that don't exist");
	} else if (!skd_ir_names_function(opcode)) {
		return;
	} else if (idx >= n_functions) {
		skd_ir_verify_fail(verify, inst, "calls a function that doesn't exist");
	}
	const SKDIRFunction* const callee = skd_slice_load(module->functions, idx);
	if (callee->opcode != SKD_IR_NOP) {
		skd_ir_verify_fail(verify, inst,
			"calls a primitive and primitives are instructions that cannot be called");
	} else if ((verify->function->stages & ~callee->stages) != 0) {
		skd_ir_verify_fail(verify, inst, "calls a function from stages the function is not allowed in");
	} else if (region > callee->scope && opcode == SKD_IR_CALL) {
		skd_ir_verify_fail(verify, inst,
			"calls a function from a region less uniform than the function allows");
	}
	skd_vec_push(ctx, verify->calls, idx);
}

static const SKDType* skd_ir_verify_typeof(const SKDIRVerify* verify, SKDIRValue value) {
	return skd_ir_value_type(verify->function, value);
}

static const SKDType* skd_ir_verify_operand(const SKDIRVerify* verify, const SKDIRInst* inst,
                                            SKDLength index)
{
	return index < skd_slice_length(skd_ir_operands(inst))
		? skd_ir_operand_type(verify->module, verify->function, inst, index)
		: SKD_NULLPTR;
}

static SKDBool skd_ir_verify_of(const SKDType* type, SKDUint32 mask, SKDScalarType* scalar) {
	return skd_type_lane(type, scalar) && (mask >> scalar->kind & 1) != 0;
}

static SKDBool skd_ir_verify_number(const SKDType* type, SKDUint32 mask) {
	SKDScalarType scalar;
	return skd_type_component(type, &scalar) && (mask >> scalar.kind & 1) != 0;
}

static SKDBool skd_ir_verify_lanes_of(const SKDType* type, SKDUint32 mask, SKDUint32 lanes) {
	SKDScalarType scalar;
	return skd_ir_verify_of(type, mask, &scalar) && skd_type_lanes(type) == lanes;
}

static SKDBool skd_ir_verify_lane(const SKDType* type, const SKDType* of) {
	SKDScalarType scalar;
	return type->kind == SKD_TYPE_KIND_SCALAR && skd_type_component(of, &scalar)
	    && skd_type_scalar_equal(type->as.scalar, scalar);
}

static SKDBool skd_ir_verify_fits(const SKDType* operand, const SKDType* result, SKDBool splat) {
	return operand == result || (splat && skd_ir_verify_lane(operand, result));
}

static SKDBool skd_ir_verify_all(const SKDIRVerify* verify, const SKDIRInst* inst, SKDLength first,
                                 const SKDType* type, SKDBool splat)
{
	const SKDIROpcode opcode = skd_ir_opcode(inst);
	for (SKDLength n = skd_slice_length(skd_ir_operands(inst)), i = first; i < n; i++) {
		if (skd_ir_is_fixed(opcode, i) || skd_ir_is_none(skd_ir_operand(inst, i))) {
			continue;
		}
		const SKDType* const have = skd_ir_verify_operand(verify, inst, i);
		if (!have || !skd_ir_verify_fits(have, type, splat)) {
			return false;
		}
	}
	return true;
}

static SKDBool skd_ir_verify_results(const SKDIRVerify* verify, const SKDIRInst* inst,
                                     SKDUint32 first, const SKDType* type, SKDBool splat)
{
	const SKDIRValue result = skd_ir_result(inst);
	const SKDUint32 count = skd_ir_result_count(verify->module, verify->function, inst);
	for (SKDUint32 i = first; i < count; i++) {
		if (!skd_ir_verify_fits(skd_ir_verify_typeof(verify, result + i), type, splat)) {
			return false;
		}
	}
	return true;
}

static const SKDType* skd_ir_verify_element(const SKDIRVerify* verify, const SKDIRInst* inst,
                                            const SKDType* aggregate, SKDLength operand)
{
	const SKDBool unsized = skd_type_unsized(aggregate);
	const SKDUint32 index = skd_ir_index(inst, operand);
	const SKDBool literal = skd_ir_is_literal_at(inst, operand);
	const SKDType* const type = skd_ir_verify_typeof(verify, index);
	if (aggregate->kind == SKD_TYPE_KIND_TUPLE) {
		return SKD_NULLPTR;
	} else if (literal && (unsized || index < skd_type_length(aggregate))) {
		return skd_type_member(aggregate, index);
	} else if (aggregate->kind == SKD_TYPE_KIND_STRUCT) {
		return SKD_NULLPTR;
	} else if (literal || (type && type->kind == SKD_TYPE_KIND_ENUM)) {
		return skd_type_member(aggregate, 0);
	}
	return type && skd_ir_verify_lanes_of(type, SKD_IR_VERIFY_INT, 1)
		? skd_type_member(aggregate, 0)
		: SKD_NULLPTR;
}

// Check the operands from first on against a list of types, or the members of an aggregate.
static SKDBool skd_ir_verify_each(const SKDIRVerify* verify, const SKDIRInst* inst, SKDLength first,
                                  SKDLength length, const SKDType* const* types,
                                  const SKDType* aggregate)
{
	if (skd_slice_length(skd_ir_operands(inst)) != first + length) {
		return false;
	}
	for (SKDLength i = 0; i < length; i++) {
		const SKDType* const want = types ? types[i] : skd_type_member(aggregate, i);
		if (skd_ir_verify_operand(verify, inst, first + i) != want) {
			return false;
		}
	}
	return true;
}

static SKDBool skd_ir_verify_construct(const SKDIRVerify* verify, const SKDIRInst* inst,
                                       const SKDType* result)
{
	const SKDIRValues operands = skd_ir_operands(inst);
	SKDLength lanes = 0;
	SKDScalarType own;
	switch (result->kind) {
	case SKD_TYPE_KIND_VECTOR:
		for skd_slice_enumerate(i, operands) {
			const SKDType* const arg = skd_ir_verify_operand(verify, inst, i);
			if (!arg || !skd_ir_verify_of(arg, SKD_IR_VERIFY_ANY, &own)
			 || !skd_type_scalar_equal(own, skd_type_scalar_of(result)))
			{
				return false;
			}
			lanes += skd_type_lanes(arg);
		}
		return lanes == skd_type_lanes(result);
	case SKD_TYPE_KIND_MATRIX: case SKD_TYPE_KIND_ARRAY: case SKD_TYPE_KIND_TABLE:
	case SKD_TYPE_KIND_STRUCT:
		return skd_ir_verify_each(verify, inst, 0, skd_type_length(result), SKD_NULLPTR, result);
	default: return false;
	}
}

// Shuffle masks are encoded with two bits per lane of the result.
static SKDBool skd_ir_verify_shuffle(const SKDType* source, const SKDType* result, SKDUint32 mask) {
	SKDScalarType to;
	if (source->kind != SKD_TYPE_KIND_VECTOR || !skd_ir_verify_of(result, SKD_IR_VERIFY_ANY, &to)
	 || !skd_type_scalar_equal(skd_type_scalar_of(source), to))
	{
		return false;
	}
	for (SKDUint32 n = skd_type_lanes(result), i = 0; i < n; i++) {
		if ((mask >> (i * 2) & 3) >= skd_type_lanes(source)) {
			return false;
		}
	}
	return true;
}

// Check for scalars or vectors of 16- or 32-bit floats, or of 32-bit integers, as GLSL.std.450
// accepts them.
static SKDBool skd_ir_verify_numeric(const SKDType* type, SKDUint32 kinds) {
	SKDScalarType scalar;
	return skd_ir_verify_of(type, kinds, &scalar)
	    && (scalar.bits == 32 || (scalar.kind == SKD_SCALAR_KIND_FLOAT && scalar.bits == 16));
}

static SKDBool skd_ir_verify_bits(const SKDType* type, SKDUint32 kinds, SKDUint32 lanes,
                                  SKDUint32 bits)
{
	return skd_ir_verify_lanes_of(type, kinds, lanes) && skd_type_scalar_of(type).bits == bits;
}

static SKDBool skd_ir_verify_compare(const SKDType* left, const SKDType* right,
                                     const SKDType* result, SKDUint32 mask)
{
	const SKDType* const wide = skd_type_lanes(left) >= skd_type_lanes(right) ? left : right;
	const SKDBool nominal = left == right
	                     && (left->kind == SKD_TYPE_KIND_ENUM || left->kind == SKD_TYPE_KIND_DOMAIN);
	SKDScalarType scalar;
	if (!skd_ir_verify_bits(result, SKD_IR_VERIFY_BOOL, skd_type_lanes(wide), 32)) {
		return false;
	} else if (nominal && skd_ir_verify_of(skd_type_underlying(left), mask, &scalar)) {
		return true;
	}
	return skd_ir_verify_of(wide, mask, &scalar)
	    && skd_ir_verify_fits(wide == left ? right : left, wide, true);
}

static SKDBool skd_ir_verify_conversion(const SKDType* from, const SKDType* to, SKDBool bitcast) {
	SKDScalarType a;
	SKDScalarType b;
	const SKDUint32 have = skd_type_kinds(skd_type_underlying(from));
	const SKDUint32 want = skd_type_kinds(skd_type_underlying(to));
	if (bitcast && (skd_type_is_handle(from) || skd_type_is_handle(to))) {
		return skd_type_is_handle(from)
			? skd_type_fits_handle(from, to)
			: skd_type_fits_handle(to, from);
	} else if (bitcast) {
		return skd_ir_verify_of(from, SKD_IR_VERIFY_NUMBER, &a)
		    && skd_ir_verify_of(to, SKD_IR_VERIFY_NUMBER, &b)
		    && a.bits * skd_type_lanes(from) == b.bits * skd_type_lanes(to);
	} else if ((want == SKD_IR_VERIFY_BOOL) != (have == SKD_IR_VERIFY_BOOL)
	        && (want == SKD_IR_VERIFY_BOOL
	         || (!skd_type_is_generic(from) && !skd_type_is_generic(to))))
	{
		return false;
	} else if (from->kind == SKD_TYPE_KIND_ENUM || to->kind == SKD_TYPE_KIND_ENUM
	        || from->kind == SKD_TYPE_KIND_DOMAIN || to->kind == SKD_TYPE_KIND_DOMAIN)
	{
		return skd_type_underlying(from)->kind == SKD_TYPE_KIND_SCALAR
		    && skd_type_underlying(to)->kind == SKD_TYPE_KIND_SCALAR;
	}
	const SKDBool lanes = from->kind == SKD_TYPE_KIND_MATRIX && to->kind == SKD_TYPE_KIND_MATRIX
		? skd_type_cols(from) == skd_type_cols(to) && skd_type_rows(from) == skd_type_rows(to)
		: skd_type_lanes(from) == skd_type_lanes(to);
	return skd_ir_verify_number(from, SKD_IR_VERIFY_ANY)
	    && skd_ir_verify_number(to, SKD_IR_VERIFY_ANY) && from->kind == to->kind && lanes;
}

static SKDBool skd_ir_verify_square(const SKDType* type) {
	const SKDScalarType scalar = skd_type_scalar_of(type);
	return type->kind == SKD_TYPE_KIND_MATRIX && skd_type_cols(type) == skd_type_rows(type)
	    && scalar.kind == SKD_SCALAR_KIND_FLOAT && (scalar.bits == 16 || scalar.bits == 32);
}

static SKDBool skd_ir_verify_packed(const SKDType* packed, const SKDType* word, SKDUint32 kinds,
                                    SKDUint32 lanes)
{
	return skd_ir_verify_bits(packed, kinds, lanes, 32)
	    && skd_ir_verify_bits(word, SKD_IR_VERIFY_UINT, 1, 32);
}

static SKDBool skd_ir_verify_dims(const SKDType* type, const SKDType* scalar, SKDArg cols,
                                  SKDArg rows)
{
	if (!cols.type) {
		return type->kind == SKD_TYPE_KIND_VECTOR && skd_type_scalar_part(type) == scalar
		    && skd_arg_equal(*skd_slice_data(type->args), rows);
	} else if (type->kind != SKD_TYPE_KIND_MATRIX || skd_type_scalar_part(type) != scalar) {
		return false;
	}
	const SKDType* const column = *skd_slice_data(type->parts);
	return skd_arg_equal(*skd_slice_data(type->args), cols)
	    && skd_arg_equal(*skd_slice_data(column->args), rows);
}

static SKDBool skd_ir_verify_sampled(const SKDType* sampled, const SKDType* texture) {
	return sampled->kind == SKD_TYPE_KIND_IMAGE && texture->kind == SKD_TYPE_KIND_IMAGE
	    && sampled->as.image.kind == SKD_IMAGE_SAMPLED && texture->as.image.kind == SKD_IMAGE_TEXTURE
	    && sampled->as.image.dimensions == texture->as.image.dimensions
	    && sampled->as.image.layered == texture->as.image.layered
	    && sampled->as.image.multisampled == texture->as.image.multisampled
	    && *skd_slice_data(sampled->parts) == *skd_slice_data(texture->parts)
	    && skd_arg_equal(skd_slice_load(sampled->args, 0), skd_slice_load(texture->args, 0))
	    && skd_arg_equal(skd_slice_load(sampled->args, 1), skd_slice_load(texture->args, 1));
}

static SKDUint32 skd_ir_verify_image_bits(SKDIROpcode opcode, const SKDType* image) {
	const SKDUint32 offset = image->as.image.dimensions == 6 ? 0 : SKD_IR_IMAGE_OFFSET;
	switch (opcode) {
	case SKD_IR_SAMPLE:    return SKD_IR_IMAGE_BIAS | offset | SKD_IR_IMAGE_CLAMP;
	case SKD_IR_SAMPLELOD:
		return SKD_IR_IMAGE_LEVEL | SKD_IR_IMAGE_GRAD | offset | SKD_IR_IMAGE_CLAMP;
	default:
		return image->as.image.dimensions == 2 ? offset | SKD_IR_IMAGE_OFFSETS : offset;
	}
}

static SKDBool skd_ir_verify_query(const SKDIRVerify* verify, const SKDIRInst* inst,
                                   const SKDType* image, const SKDType* r)
{
	const SKDIROpcode opcode = skd_ir_opcode(inst);
	const SKDType* const level = skd_ir_verify_operand(verify, inst, 1);
	if (image->kind != SKD_TYPE_KIND_IMAGE) {
		return false;
	}
	const SKDUint32 dimensions = image->as.image.dimensions;
	const SKDUint32 lanes = (dimensions == 6 ? 2 : dimensions) + image->as.image.layered;
	if (opcode == SKD_IR_QUERYSAMPLES) {
		return image->as.image.multisampled && skd_ir_verify_bits(r, SKD_IR_VERIFY_UINT, 1, 32);
	}
	return (skd_type_is_mipmapped(image) || (opcode == SKD_IR_QUERYSIZE && !level))
	    && (!level || skd_ir_verify_bits(level, SKD_IR_VERIFY_INT, 1, 32))
	    && skd_ir_verify_bits(r, SKD_IR_VERIFY_UINT, opcode == SKD_IR_QUERYLEVELS ? 1 : lanes, 32);
}

static SKDBool skd_ir_verify_sample(const SKDIRVerify* verify, const SKDIRInst* inst,
                                    const SKDType* image, const SKDType* r, const SKDType* s)
{
	const SKDIROpcode opcode = skd_ir_opcode(inst);
	const SKDIROpcode dense = skd_ir_dense(opcode);
	const SKDIROpcode plain = skd_ir_plain(dense);
	const SKDBool sparse = dense != opcode;
	const SKDBool compared = plain != dense;
	const SKDType* const at = skd_ir_verify_operand(verify, inst, 1);
	const SKDBool layered = image->kind == SKD_TYPE_KIND_IMAGE && image->as.image.layered;
	if (image->kind != SKD_TYPE_KIND_IMAGE || image->as.image.kind != SKD_IMAGE_SAMPLED
	 || (layered && dense == SKD_IR_QUERYLOD) || image->as.image.multisampled
	 || !skd_ir_verify_bits(at, SKD_IR_VERIFY_FLOAT, skd_type_coordinates(image) + layered, 32))
	{
		return false;
	} else if (dense == SKD_IR_QUERYLOD) {
		return skd_ir_verify_bits(r, SKD_IR_VERIFY_FLOAT, 1, 32) && s == r;
	}
	const SKDUint32 dimensions = image->as.image.dimensions;
	const SKDBool flat = dimensions == 2 || dimensions == 6;
	const SKDBool component = skd_ir_is_literal_at(inst, 2) && skd_ir_index(inst, 2) <= 3;
	const SKDType* const lane = *skd_slice_data(image->parts);
	const SKDType* const reference = compared ? skd_ir_verify_operand(verify, inst, 2) : lane;
	if ((plain == SKD_IR_GATHER && !flat) || (dense == SKD_IR_GATHER && !component)
	 || (compared && (!flat || lane != &SKD_TYPE_F32 || reference != lane)))
	{
		return false;
	}
	const SKDBool four = r->kind == SKD_TYPE_KIND_VECTOR && skd_type_lanes(r) == 4
	                  && skd_type_scalar_part(r) == lane;
	const SKDBool texel = compared && plain != SKD_IR_GATHER ? r == lane : four;
	const SKDLength count = skd_slice_length(skd_ir_operands(inst));
	const SKDUint32 bits = skd_ir_index(inst, skd_ir_image_mask(opcode));
	const SKDUint32 lod = bits & (SKD_IR_IMAGE_LEVEL | SKD_IR_IMAGE_GRAD);
	const SKDUint32 shifts = bits & (SKD_IR_IMAGE_OFFSET | SKD_IR_IMAGE_OFFSETS);
	const SKDUint32 lanes = skd_type_coordinates(image);
	const SKDLength grad = skd_ir_image_operand(inst, SKD_IR_IMAGE_GRAD);
	const SKDLength offset = skd_ir_image_operand(inst, SKD_IR_IMAGE_OFFSET);
	const SKDLength offsets = skd_ir_image_operand(inst, SKD_IR_IMAGE_OFFSETS);
	const SKDBool explicit_lod = plain == SKD_IR_SAMPLELOD;
	if (!texel || (sparse && (dimensions == 1 || !skd_ir_verify_bits(s, SKD_IR_VERIFY_BOOL, 1, 32)))
	 || (bits & ~skd_ir_verify_image_bits(plain, image)) != 0
	 || (shifts & (shifts - 1)) != 0 || skd_ir_image_count(inst) != count
	 || (explicit_lod && (lod == 0 || (lod & (lod - 1)) != 0))
	 || (explicit_lod && (bits & SKD_IR_IMAGE_CLAMP) != 0 && lod != SKD_IR_IMAGE_GRAD))
	{
		return false;
	}
	for (SKDLength i = skd_ir_image_mask(dense) + 1; i < count; i++) {
		const SKDType* const type = skd_ir_verify_operand(verify, inst, i);
		const SKDBool shifted = i == offset || i == offsets;
		SKDBool fits;
		if (i == offset) {
			fits = skd_ir_verify_bits(type, SKD_IR_VERIFY_SINT, lanes, 32);
		} else if (i == offsets) {
			fits = type->kind == SKD_TYPE_KIND_ARRAY && skd_type_length(type) == 4
			    && skd_ir_verify_bits(skd_type_elem(type), SKD_IR_VERIFY_SINT, 2, 32);
		} else if (i == grad || i == grad + 1) {
			fits = skd_ir_verify_bits(type, SKD_IR_VERIFY_FLOAT, lanes, 32);
		} else {
			fits = skd_ir_verify_bits(type, SKD_IR_VERIFY_FLOAT, 1, 32);
		}
		if (!fits || (shifted && !skd_ir_is_constant_operand(verify->function, inst, i))) {
			return false;
		}
	}
	return true;
}

static SKDBool skd_ir_verify_layer(const SKDType* layer, const SKDType* image) {
	return layer->kind == SKD_TYPE_KIND_IMAGE && !layer->as.image.layered
	    && layer->as.image.dimensions == image->as.image.dimensions
	    && layer->as.image.kind == image->as.image.kind
	    && layer->as.image.multisampled == image->as.image.multisampled
	    && *skd_slice_data(layer->parts) == *skd_slice_data(image->parts)
	    && skd_type_layers(layer) == 0
	    && skd_arg_equal(skd_slice_load(layer->args, 1), skd_slice_load(image->args, 1));
}

static SKDBool skd_ir_verify_returns(const SKDIRVerify* verify, const SKDIRInst* inst,
                                     const SKDType* result)
{
	const SKDIRValue first = skd_ir_result(inst);
	if (result->kind != SKD_TYPE_KIND_TUPLE) {
		return skd_ir_verify_typeof(verify, first) == result;
	}
	for (SKDLength n = skd_type_length(result), i = 0; i < n; i++) {
		if (skd_ir_verify_typeof(verify, first + (SKDIRValue)i) != skd_type_member(result, i)) {
			return false;
		}
	}
	return true;
}

static SKDBool skd_ir_verify_fixed(const SKDIRInst* inst) {
	const SKDIRValues operands = skd_ir_operands(inst);
	return skd_ir_find_invalid_operand(skd_ir_opcode(inst), operands) == skd_slice_length(operands);
}

static SKDBool skd_ir_verify_literal(const SKDType* type, SKDIROperand operand) {
	const SKDType* const plain = skd_type_underlying(type);
	const SKDBool param = type->kind == SKD_TYPE_KIND_PARAM;
	if (param && skd_type_kinds(type) == 0) {
		return false;
	} else if (!param && plain->kind != SKD_TYPE_KIND_SCALAR) {
		return false;
	}
	const SKDUint64 imm = skd_ir_literal_imm(type, operand);
	const SKDIROperand canonical = skd_ir_literal_of(type, imm);
	const SKDScalarType scalar = plain->as.scalar;
	if (canonical.word != operand.word || (operand.wide && canonical.high != operand.high)) {
		return false;
	} else if (param || scalar.kind != SKD_SCALAR_KIND_FLOAT || scalar.bits != 16) {
		return true;
	}
	return skd_const_round(type, imm) == imm;
}

static SKDBool skd_ir_verify_literals(const SKDIRVerify* verify, const SKDIRInst* inst) {
	const SKDUint32 opcode = skd_ir_opcode(inst);
	for skd_slice_enumerate(i, skd_ir_operands(inst)) {
		if (!skd_ir_is_literal_at(inst, i)) {
			continue;
		}
		const SKDType* const type = skd_ir_is_fixed(opcode, i)
			? &SKD_TYPE_U32
			: skd_ir_operand_type(verify->module, verify->function, inst, i);
		if (!type || !skd_ir_verify_literal(type, skd_ir_operand(inst, i))) {
			return false;
		}
	}
	return skd_ir_verify_fixed(inst);
}

static SKDUint32 skd_ir_verify_texels(const SKDType* image) {
	return skd_type_coordinates(image) + (image->as.image.layered && image->as.image.dimensions != 6);
}

static SKDBool skd_ir_verify_image_access(const SKDIRVerify* verify, const SKDIRInst* inst,
                                          const SKDType* image, const SKDType* texel, SKDBool extra,
                                          SKDBool level)
{
	const SKDLength n_operands = skd_slice_length(skd_ir_operands(inst));
	const SKDType* const coords = skd_ir_verify_operand(verify, inst, 1);
	const SKDType* const last = skd_ir_verify_operand(verify, inst, n_operands - 1);
	return (image->as.image.multisampled ? extra : !extra || level)
	    && (!extra || skd_ir_verify_lanes_of(last, SKD_IR_VERIFY_INT, 1))
	    && skd_ir_verify_bits(coords, SKD_IR_VERIFY_SINT, skd_ir_verify_texels(image), 32) && texel
	    && texel->kind == SKD_TYPE_KIND_VECTOR && skd_type_lanes(texel) == 4
	    && skd_type_scalar_part(texel) == *skd_slice_data(image->parts);
}

static SKDBool skd_ir_verify_atomic(const SKDIRVerify* verify, const SKDIRInst* inst,
                                    const SKDType* reference, const SKDType* r, SKDUint32 kinds)
{
	const SKDLength n_operands = skd_slice_length(skd_ir_operands(inst));
	const SKDType* const target = skd_type_nonref(reference);
	if (reference->kind != SKD_TYPE_KIND_REFERENCE || target->kind != SKD_TYPE_KIND_SCALAR
	 || !skd_ir_verify_number(target, kinds) || (r && r != target)
	 || !skd_type_bound_allows(SKD_BOUND_ATOMIC, skd_type_space_of(reference)))
	{
		return false;
	}
	for (SKDLength i = 1; i + 2 < n_operands; i++) {
		if (skd_ir_verify_operand(verify, inst, i) != target) {
			return false;
		}
	}
	return true;
}

// Type checking for the operands and results of every opcode. Everything downstream of the verifier
// depends on this. Loading an IR image must be verified to prevent out of bounds and type
// confusion.
static SKDBool skd_ir_verify_kinds(const SKDType* type, SKDUint32 kinds, SKDUint32 types) {
	SKDScalarType scalar;
	if (types & SKD_IR_TYPES_MATRIX) {
		return skd_ir_verify_number(type, kinds);
	}
	return types & SKD_IR_TYPES_W32
		? skd_ir_verify_numeric(type, kinds)
		: skd_ir_verify_of(type, kinds, &scalar);
}

static SKDBool skd_ir_verify_ray_query(const SKDIRVerify* verify, const SKDIRInst* inst,
                                       const SKDType* a, const SKDType* r)
{
	const SKDIROpcode opcode = skd_ir_opcode(inst);
	const SKDBool query = a && a->kind == SKD_TYPE_KIND_RAYQUERY;
	const SKDBool fixed = skd_ir_is_fixed(opcode, 1);
	if (opcode == SKD_IR_RAYQUERY) {
		const SKDType* const types[6] = {
			&SKD_TYPE_U32, &SKD_TYPE_U32, SKD_NULLPTR, &SKD_TYPE_F32, SKD_NULLPTR, &SKD_TYPE_F32
		};
		for (SKDLength i = 0; i < 6; i++) {
			const SKDType* const have = skd_ir_verify_operand(verify, inst, i + 1);
			const SKDBool ok = types[i]
				? have == types[i]
				: skd_ir_verify_bits(have, SKD_IR_VERIFY_FLOAT, 3, 32);
			if (!ok) {
				return false;
			}
		}
		return a && a->kind == SKD_TYPE_KIND_ACCELERATION && r && r->kind == SKD_TYPE_KIND_RAYQUERY;
	} else if (!query || (fixed && skd_ir_index(inst, 1) > 1)) {
		return false;
	}
	switch (opcode) {
	case SKD_IR_RQCONFIRM: return true;
	case SKD_IR_RQPROCEED: case SKD_IR_RQFRONTFACE:
		return skd_ir_verify_bits(r, SKD_IR_VERIFY_BOOL, 1, 32);
	case SKD_IR_RQTYPE: case SKD_IR_RQINSTANCE: case SKD_IR_RQINSTANCEID: case SKD_IR_RQPRIMITIVE:
	case SKD_IR_RQGEOMETRY:
		return skd_ir_verify_bits(r, SKD_IR_VERIFY_UINT, 1, 32);
	case SKD_IR_RQDISTANCE:
		return skd_ir_verify_bits(r, SKD_IR_VERIFY_FLOAT, 1, 32);
	case SKD_IR_RQBARYCENTRICS: return skd_ir_verify_bits(r, SKD_IR_VERIFY_FLOAT, 2, 32);
	case SKD_IR_RQOBJECTORIGIN: case SKD_IR_RQOBJECTDIRECTION:
		return skd_ir_verify_bits(r, SKD_IR_VERIFY_FLOAT, 3, 32);
	case SKD_IR_RQOBJECTTOWORLD: case SKD_IR_RQWORLDTOOBJECT:
		return r && r->kind == SKD_TYPE_KIND_MATRIX && skd_type_scalar_part(r) == &SKD_TYPE_F32
		    && skd_type_cols(r) == 4 && skd_type_rows(r) == 3;
	default: return false;
	}
}

static SKDBool skd_ir_verify_typing(const SKDIRVerify* verify, const SKDIRInst* inst) {
	const SKDIROpcode opcode = skd_ir_opcode(inst);
	const SKDIRValues operands = skd_ir_operands(inst);
	const SKDIRValue result = skd_ir_result(inst);
	const SKDUint32 results = skd_ir_result_count(verify->module, verify->function, inst);
	const SKDUint32 kinds = SKD_IR_OPCODES[opcode].kinds;
	const SKDUint32 types = SKD_IR_OPCODES[opcode].types;
	SKDScalarType scalar;
	SKDArg cols;
	SKDArg rows;
	const SKDBool refers = opcode == SKD_IR_ALLOCA || opcode == SKD_IR_GLOBAL
	                    || opcode == SKD_IR_ACCESS || opcode == SKD_IR_TEXEL;
	// Out of range results are reported later, once results are defined. A ray query lives only in
	// values made by rayquery and read by ray query instructions and calls.
	for (SKDUint32 i = 0; i < results; i++) {
		const SKDType* const type = skd_ir_verify_typeof(verify, result + i);
		if (!type) {
			return true;
		} else if ((type->kind == SKD_TYPE_KIND_REFERENCE && !refers)
		        || type->kind == SKD_TYPE_KIND_SIGNATURE || skd_type_is_function(type)
		        || (skd_type_has_query(skd_type_nonref(type)) && opcode != SKD_IR_RAYQUERY))
		{
			return false;
		}
	}
	const SKDBool queries = skd_ir_is_ray_query(opcode) || opcode == SKD_IR_CALL;
	for skd_slice_enumerate(i, operands) {
		const SKDType* const type = skd_ir_is_literal_at(inst, i)
			? SKD_NULLPTR
			: skd_ir_verify_typeof(verify, skd_slice_load(operands, i));
		if (type && (type->kind == SKD_TYPE_KIND_SIGNATURE || skd_type_is_function(type)
		          || (skd_type_has_query(skd_type_nonref(type)) && !queries)))
		{
			return false;
		}
	}
	if (!skd_ir_verify_literals(verify, inst)) {
		return false;
	}
	const SKDBool typed = skd_ir_is_typed(opcode);
	const SKDType* const b = skd_ir_verify_operand(verify, inst, 1);
	if (typed && b != skd_slice_load(verify->module->named, skd_ir_index(inst, 0))) {
		return false;
	}
	const SKDType* const r = results != 0 ? skd_ir_verify_typeof(verify, result) : SKD_NULLPTR;
	const SKDType* const s = results > 1 ? skd_ir_verify_typeof(verify, result + 1) : SKD_NULLPTR;
	const SKDType* const a = skd_ir_verify_operand(verify, inst, typed);
	const SKDType* const c = skd_ir_verify_operand(verify, inst, 2);
	const SKDBool rref = r && r->kind == SKD_TYPE_KIND_REFERENCE;
	const SKDBool aref = a && a->kind == SKD_TYPE_KIND_REFERENCE;
	if (types & SKD_IR_TYPES_COMPARE) {
		return skd_ir_verify_compare(a, b ? b : a, r, kinds);
	} else if (types & SKD_IR_TYPES_SAME) {
		return skd_ir_verify_kinds(r, kinds, types)
		    && skd_ir_verify_all(verify, inst, 0, r, (types & SKD_IR_TYPES_SPLAT) != 0)
		    && skd_ir_verify_results(verify, inst, 1, r, false);
	}
	// Opcodes missing from this switch are either fine with any type or checked somewhere else.
	switch (opcode) {
	case SKD_IR_NURI:
		return a == r;
	case SKD_IR_IV_CONST:
		return skd_ir_verify_lanes_of(r, SKD_IR_VERIFY_INT, 1) && a == r;
	case SKD_IR_LATCH_CONST:
		return skd_ir_verify_lanes_of(a, SKD_IR_VERIFY_INT, 1) && b == a;
	case SKD_IR_IPOWI_VIRT: case SKD_IR_FPOWI_VIRT:
		return skd_ir_verify_number(r, kinds) && a == r
		    && (r->kind != SKD_TYPE_KIND_MATRIX || skd_type_cols(r) == skd_type_rows(r));
	case SKD_IR_IDOT: case SKD_IR_FDOT:
		return a->kind == SKD_TYPE_KIND_VECTOR && a == b
		    && skd_ir_verify_of(a, kinds, &scalar) && r == skd_type_member(a, 0);
	case SKD_IR_FCROSS:
		return skd_ir_verify_lanes_of(r, SKD_IR_VERIFY_FLOAT, 3) && a == r && b == r;
	case SKD_IR_MFMUL:
		return skd_type_product(a, b, &cols, &rows)
		    && skd_ir_verify_dims(r, skd_type_scalar_part(a), cols, rows);
	case SKD_IR_MTRANSPOSE:
		return a->kind == SKD_TYPE_KIND_MATRIX
		    && skd_ir_verify_dims(r, skd_type_scalar_part(a),
			*skd_slice_data(skd_slice_data(a->parts)[0]->args), *skd_slice_data(a->args));
	case SKD_IR_MEMBER_VIRT: case SKD_IR_RANK_VIRT: {
		const SKDUint32 lane = opcode == SKD_IR_MEMBER_VIRT ? SKD_IR_VERIFY_BOOL : SKD_IR_VERIFY_UINT;
		return a->kind == SKD_TYPE_KIND_DOMAIN && skd_ir_verify_bits(r, lane, 1, 32);
	}
	case SKD_IR_ANY: case SKD_IR_ALL:
		return a->kind == SKD_TYPE_KIND_VECTOR && skd_ir_verify_of(a, kinds, &scalar)
		    && skd_ir_verify_bits(r, SKD_IR_VERIFY_BOOL, 1, 32);
	case SKD_IR_SELECT:
		return skd_ir_verify_of(a, SKD_IR_VERIFY_BOOL, &scalar) && scalar.bits == 32
		    && (skd_type_lanes(a) == 1 || skd_type_lanes(a) == skd_type_lanes(r))
		    && skd_ir_verify_all(verify, inst, 1, r, true);
	case SKD_IR_CONVERT: case SKD_IR_BITCAST:
		return skd_ir_verify_conversion(a, r, opcode == SKD_IR_BITCAST);
	case SKD_IR_CONSTRUCT: return skd_ir_verify_construct(verify, inst, r);
	case SKD_IR_EXTRACT:
		return r == skd_ir_verify_element(verify, inst, a, 1);
	case SKD_IR_INSERT:
		return a == r && b == skd_ir_verify_element(verify, inst, r, 2);
	case SKD_IR_SHUFFLE: return skd_ir_verify_shuffle(a, r, skd_ir_index(inst, 1));
	case SKD_IR_ALLOCA:
		return rref && skd_type_in(r, SKD_SPACE_THREAD)
		    && !skd_type_is_runtime_sized(skd_type_nonref(r));
	case SKD_IR_GLOBAL: {
		const SKDUint32 id = skd_ir_index(inst, 0);
		const SKDIRGlobal* const global = skd_slice_load(verify->module->globals, id);
		const SKDIRBind kind = (SKDIRBind)global->binding.kind;
		const SKDBool constant = global->storage == SKD_IR_STORAGE_CONSTANT
		                      || kind == SKD_IR_BIND_CONSTANT || kind == SKD_IR_BIND_HEAP;
		const SKDSpace space = global->storage == SKD_IR_STORAGE_WORKGROUP
			? SKD_SPACE_WORKGROUP
			: (constant ? SKD_SPACE_CONSTANT : SKD_SPACE_STORAGE);
		return global->storage == SKD_IR_STORAGE_BOUND && skd_ir_bind_is_handle(kind)
			? r == global->symbol.type
			: rref && skd_type_in(r, space) && skd_type_nonref(r) == global->symbol.type;
	}
	case SKD_IR_ACCESS:
		return aref && rref && skd_type_space_of(r) == skd_type_space_of(a)
		    && skd_type_nonref(r) == skd_ir_verify_element(verify, inst, skd_type_nonref(a), 1);
	case SKD_IR_LOAD:
		return aref && skd_type_readable(skd_type_space_of(a)) && skd_type_nonref(a) == r;
	case SKD_IR_STORE:
		return aref && skd_type_writable(skd_type_space_of(a)) && skd_type_nonref(a) == b;
	case SKD_IR_TEXEL:
		return a->kind == SKD_TYPE_KIND_IMAGE && a->as.image.kind == SKD_IMAGE_STORAGE
		    && (skd_slice_length(operands) == 3) == a->as.image.multisampled
		    && (!c || skd_ir_verify_lanes_of(c, SKD_IR_VERIFY_INT, 1))
		    && skd_ir_verify_bits(b, SKD_IR_VERIFY_SINT, skd_ir_verify_texels(a), 32) && rref
		    && skd_type_in(r, SKD_SPACE_IMAGE) && skd_type_nonref(r) == *skd_slice_data(a->parts);
	case SKD_IR_IMGLOAD: {
		const SKDBool extra = skd_slice_length(operands) == 3;
		if (a->kind != SKD_TYPE_KIND_IMAGE) {
			return false;
		}
		const SKDBool storage = a->as.image.kind == SKD_IMAGE_STORAGE;
		return skd_ir_verify_image_access(verify, inst, a, r, extra, !storage)
		    && (storage || a->as.image.dimensions != 6);
	}
	case SKD_IR_IMGSTORE: {
		const SKDBool extra = skd_slice_length(operands) == 4;
		return a->kind == SKD_TYPE_KIND_IMAGE && a->as.image.kind == SKD_IMAGE_STORAGE
		    && skd_ir_verify_image_access(verify, inst, a, c, extra, false);
	}
	case SKD_IR_INPUT: return skd_ir_context_typed((SKDIRContext)skd_ir_index(inst, 0), r);
	case SKD_IR_LAYER:
		return a->kind == SKD_TYPE_KIND_IMAGE && a->as.image.layered && skd_ir_verify_layer(r, a)
		    && (skd_ir_is_literal_at(inst, 1) || skd_ir_verify_lanes_of(b, SKD_IR_VERIFY_INT, 1));
	case SKD_IR_SAMPLED:
		return skd_ir_verify_sampled(r, a) && b->kind == SKD_TYPE_KIND_SAMPLER;
	case SKD_IR_SLOT: {
		const SKDIRInst* const def = skd_ir_operand_def(verify->function, inst, 0);
		if (!def || skd_ir_opcode(def) != SKD_IR_GLOBAL) {
			return false;
		}
		const SKDIRGlobal* const global = skd_slice_load(verify->module->globals, skd_ir_index(def, 0));
		return global->binding.kind == SKD_IR_BIND_HEAP
		    && skd_ir_verify_bits(r, SKD_IR_VERIFY_UINT, 1, 32);
	}
	case SKD_IR_SAMPLE: case SKD_IR_SAMPLELOD: case SKD_IR_GATHER: case SKD_IR_QUERYLOD:
	case SKD_IR_SPARSESAMPLE: case SKD_IR_SPARSESAMPLELOD: case SKD_IR_SPARSEGATHER:
	case SKD_IR_SAMPLECMP: case SKD_IR_SAMPLECMPLOD: case SKD_IR_GATHERCMP:
	case SKD_IR_SPARSESAMPLECMP: case SKD_IR_SPARSESAMPLECMPLOD: case SKD_IR_SPARSEGATHERCMP:
		return skd_ir_verify_sample(verify, inst, a, r, s);
	case SKD_IR_QUERYSIZE: case SKD_IR_QUERYLEVELS: case SKD_IR_QUERYSAMPLES:
		return skd_ir_verify_query(verify, inst, a, r);
	case SKD_IR_CALL: {
		const SKDUint32 id = skd_ir_index(inst, 0);
		const SKDIRFunction* const fn = skd_slice_load(verify->module->functions, id);
		const SKDType* const callee = fn->symbol.type;
		const SKDTypes params = skd_type_params(callee);
		const SKDLength count = skd_slice_length(params);
		return fn->intrinsic == SKD_IR_INTRINSIC_NONE && callee->kind == SKD_TYPE_KIND_SIGNATURE
		    && skd_slice_length(skd_type_generics(callee)) == 0
		    && skd_ir_verify_each(verify, inst, 1, count, skd_slice_data(params), SKD_NULLPTR)
		    && skd_ir_verify_returns(verify, inst, skd_type_result(callee));
	}
	case SKD_IR_IABSDIFF:
		return skd_ir_verify_of(r, kinds, &scalar) && b == a
		    && skd_ir_verify_bits(a, SKD_IR_VERIFY_SINT, skd_type_lanes(r), scalar.bits);
	case SKD_IR_MFDET: return skd_ir_verify_square(a) && skd_ir_verify_lane(r, a);
	case SKD_IR_MFINV: return skd_ir_verify_square(a) && a == r;
	case SKD_IR_FILOGB:
		return skd_ir_verify_of(a, SKD_IR_VERIFY_FLOAT, &scalar)
		    && skd_ir_verify_bits(r, kinds, skd_type_lanes(a), 32);
	case SKD_IR_FLDEXP:
		return skd_ir_verify_numeric(r, SKD_IR_VERIFY_FLOAT) && a == r
		    && skd_ir_verify_bits(b, SKD_IR_VERIFY_SINT, skd_type_lanes(r), 32);
	case SKD_IR_FLENGTH:
		return skd_ir_verify_numeric(a, SKD_IR_VERIFY_FLOAT) && skd_ir_verify_lane(r, a);
	case SKD_IR_FDIST:
		return skd_ir_verify_numeric(a, SKD_IR_VERIFY_FLOAT) && a == b && skd_ir_verify_lane(r, a);
	case SKD_IR_FREFRACT:
		return skd_ir_verify_numeric(r, SKD_IR_VERIFY_FLOAT) && a == r
		    && b == r && skd_ir_verify_lane(c, r);
	case SKD_IR_PACKSNORM2X16: case SKD_IR_PACKUNORM2X16: case SKD_IR_PACKHALF2X16:
		return skd_ir_verify_packed(a, r, kinds, 2);
	case SKD_IR_PACKSNORM4X8: case SKD_IR_PACKUNORM4X8: case SKD_IR_PACKUNORM10A2:
	case SKD_IR_PACKSNORM10A2: case SKD_IR_PACKSRGB4X8: case SKD_IR_PACK8: case SKD_IR_PACKCLAMPU8:
	case SKD_IR_PACKCLAMPS8:
		return skd_ir_verify_packed(a, r, kinds, 4);
	case SKD_IR_UNPACKSNORM2X16: case SKD_IR_UNPACKUNORM2X16: case SKD_IR_UNPACKHALF2X16:
		return skd_ir_verify_packed(r, a, kinds, 2);
	case SKD_IR_UNPACKSNORM4X8: case SKD_IR_UNPACKUNORM4X8: case SKD_IR_UNPACKUNORM10A2:
	case SKD_IR_UNPACKSNORM10A2: case SKD_IR_UNPACKSRGB4X8: case SKD_IR_UNPACKU8:
	case SKD_IR_UNPACKS8:
		return skd_ir_verify_packed(r, a, kinds, 4);
	case SKD_IR_PACKUNORM565: return skd_ir_verify_packed(a, r, kinds, 3);
	case SKD_IR_UNPACKUNORM565: return skd_ir_verify_packed(r, a, kinds, 3);
	case SKD_IR_PACKHALF:
		return skd_ir_verify_bits(a, SKD_IR_VERIFY_FLOAT, skd_type_lanes(r), 32)
		    && skd_ir_verify_bits(r, SKD_IR_VERIFY_UINT, skd_type_lanes(a), 32);
	case SKD_IR_UNPACKHALF:
		return skd_ir_verify_bits(r, SKD_IR_VERIFY_FLOAT, skd_type_lanes(a), 32)
		    && skd_ir_verify_bits(a, SKD_IR_VERIFY_UINT, skd_type_lanes(r), 32);
	case SKD_IR_DOT4ADDI8: case SKD_IR_DOT4ADDU8:
		return skd_ir_verify_bits(a, SKD_IR_VERIFY_UINT, 1, 32) && b == a && c == r
		    && skd_ir_verify_bits(r, kinds, 1, 32);
	case SKD_IR_FDOT2ADD:
		return skd_ir_verify_bits(a, SKD_IR_VERIFY_FLOAT, 2, 16) && b == a && c == r
		    && skd_ir_verify_bits(r, SKD_IR_VERIFY_FLOAT, 1, 32);
	case SKD_IR_FFREXP:
		return skd_ir_verify_numeric(a, SKD_IR_VERIFY_FLOAT) && r == a
		    && skd_ir_verify_bits(s, SKD_IR_VERIFY_SINT, skd_type_lanes(a), 32);
	case SKD_IR_SIMDELECT: case SKD_IR_SIMDALL: case SKD_IR_SIMDANY: case SKD_IR_ISHELPERLANE:
		return skd_ir_verify_bits(r, SKD_IR_VERIFY_BOOL, 1, 32) && (!a || a == r);
	case SKD_IR_SIMDIALLEQUAL: case SKD_IR_SIMDFALLEQUAL: case SKD_IR_SIMDBALLEQUAL:
		return skd_ir_verify_of(a, kinds, &scalar) && skd_ir_verify_bits(r, SKD_IR_VERIFY_BOOL, 1, 32);
	case SKD_IR_SIMDBALLOT:
		return skd_ir_verify_bits(a, kinds, 1, 32) && skd_ir_verify_bits(r, SKD_IR_VERIFY_UINT, 4, 32);
	case SKD_IR_SIMDINVERSEBALLOT: case SKD_IR_SIMDBALLOTBIT:
		return skd_ir_verify_bits(a, kinds, 4, 32) && skd_ir_verify_bits(r, SKD_IR_VERIFY_BOOL, 1, 32)
		    && (!b || skd_ir_verify_bits(b, kinds, 1, 32));
	case SKD_IR_SIMDBALLOTCOUNT: case SKD_IR_SIMDBALLOTLSB: case SKD_IR_SIMDBALLOTMSB:
		return skd_ir_verify_bits(a, kinds, 4, 32) && skd_ir_verify_bits(r, kinds, 1, 32);
	case SKD_IR_SIMDBROADCASTFIRST: case SKD_IR_QUADSWAP:
		return skd_ir_verify_of(r, kinds, &scalar) && a == r;
	case SKD_IR_SIMDBROADCAST: case SKD_IR_SIMDSHUFFLE: case SKD_IR_SIMDSHUFFLEXOR:
	case SKD_IR_SIMDSHUFFLEUP: case SKD_IR_SIMDSHUFFLEDOWN: case SKD_IR_SIMDROTATE:
	case SKD_IR_QUADBROADCAST:
		return skd_ir_verify_of(r, kinds, &scalar) && a == r
		    && skd_ir_verify_bits(b, SKD_IR_VERIFY_UINT, 1, 32);
	case SKD_IR_RETURN: {
		const SKDType* const want = skd_type_result(verify->function->symbol.type);
		if (want->kind == SKD_TYPE_KIND_TUPLE) {
			return skd_ir_verify_each(verify, inst, 0, skd_type_length(want), SKD_NULLPTR, want);
		}
		return skd_ir_verify_each(verify, inst, 0, 1, &want, want);
	}
	case SKD_IR_PHI: return skd_ir_verify_all(verify, inst, 0, r, false);
	case SKD_IR_IF: case SKD_IR_IF_CONST: return skd_ir_verify_lanes_of(a, SKD_IR_VERIFY_BOOL, 1);
	default:
		if (skd_ir_is_ray_query(opcode)) {
			return skd_ir_verify_ray_query(verify, inst, a, r);
		}
		return !skd_ir_is_atomic(opcode) || skd_ir_verify_atomic(verify, inst, a, r, kinds);
	}
}

static SKDBool skd_ir_verify_open(const SKDIRVerify* verify, const SKDIRInst* inst) {
	const SKDIRValue result = skd_ir_result(inst);
	const SKDType* const returns = skd_type_result(verify->function->symbol.type);
	const SKDUint32 results = skd_ir_result_count(verify->module, verify->function, inst);
	for (SKDLength n = results + skd_slice_length(skd_ir_operands(inst)), i = 0; i < n; i++) {
		const SKDType* const type = i < results
			? skd_ir_verify_typeof(verify, result + (SKDIRValue)i)
			: skd_ir_verify_operand(verify, inst, i - results);
		if (type && skd_type_is_generic(type)) {
			return true;
		}
	}
	return skd_ir_opcode(inst) == SKD_IR_RETURN && skd_type_is_generic(returns);
}

static SKDBool skd_ir_verify_counts(const SKDIRVerify* verify, const SKDIRInst* inst) {
	const SKDIRFunction* const fn = verify->function;
	const SKDUint32 opcode = skd_ir_opcode(inst);
	const SKDIRValues operands = skd_ir_operands(inst);
	const SKDLength n_operands = skd_slice_length(operands);
	const SKDUint32 idx = n_operands != 0 ? *skd_slice_data(operands) : 0;
	switch (opcode) {
	case SKD_IR_CALL_CONST: {
		if (n_operands == 0 || idx >= skd_slice_length(fn->callees)) {
			return false;
		}
		const SKDType* const type = skd_slice_addr(fn->callees, idx)->type;
		const SKDType* const callee = skd_type_signature(type);
		SKDLength n_passed = skd_type_arguments(callee);
		for (SKDLength n = type->kind == SKD_TYPE_KIND_PARAM ? callee->as.signature.arity : 0, i = 0;
		     i < n; i++)
		{
			n_passed += skd_type_is_const_param_at(callee, i);
		}
		return n_operands == 1 + n_passed && skd_ir_verify_literals(verify, inst);
	}
	case SKD_IR_PICK_CONST: {
		const SKDUint32 count = (SKDUint32)n_operands - 1;
		const SKDType* const type = skd_ir_verify_operand(verify, inst, 1);
		const SKDUint32 kinds = type ? skd_type_kinds(type) : 0;
		for (SKDUint32 kind = 0; kinds >> kind != 0; kind++) {
			if ((kinds >> kind & 1u) && skd_ir_pick(idx, (SKDScalarKind)kind, count) == SKD_IR_NOP) {
				return false;
			}
		}
		return kinds != 0;
	}
	default:
		return verify->generic && skd_ir_verify_open(verify, inst)
			? skd_ir_verify_literals(verify, inst)
			: skd_ir_verify_typing(verify, inst);
	}
}

static void skd_ir_verify_nested(SKDIRVerify* verify, const SKDIRInst* inst,
                                 SKDIRVerifyOwners owners, SKDIRInsts after)
{
	const SKDIRFunction* const fn = verify->function;
	const SKDIROpcode opcode = skd_ir_opcode(inst);
	const SKDUint32 count = skd_ir_opcode_blocks(opcode);
	const SKDIRBlock* const body = opcode == SKD_IR_LOOP ? skd_ir_block(fn, inst, 0) : SKD_NULLPTR;
	const SKDIRInsts none = { SKD_NULLPTR, 0 };
	SKDIRVerifyOwners inner = owners;
	SKDBitset edges;
	inner.owner = inst;
	inner.depth++;
	if (opcode == SKD_IR_LOOP_CONST) {
		inner.loop_const = inst;
	} else if (opcode != SKD_IR_IF_CONST) {
		inner.loop_const = SKD_NULLPTR;
	}
	inner.region = SKD_MAX(skd_ir_flags(inst), owners.region);
	if (count != 0 && inner.depth > SKD_IR_DEPTH) {
		skd_ir_verify_fail(verify, inst, "nests deeper than a module may");
	} else if (body && (SKDUint64)body->continues + body->breaks > SKD_IR_EDGES) {
		skd_ir_verify_fail(verify, inst, "has more edges than a loop may");
	} else if (body) {
		const SKDIRInsts heads = { skd_slice_data(body->insts), skd_ir_count_phis(body, 0) };
		skd_ir_verify_edge(verify, inst, heads, 0);
		const SKDLength bits = (SKDLength)body->continues + body->breaks;
		skd_bitset_init(verify->ctx, &edges, verify->allocator, bits);
		inner.body = body;
		inner.joins = none;
		inner.exits = after;
		inner.edges = &edges;
	} else if (opcode == SKD_IR_LOOP_CONST && skd_slice_length(after) != 0) {
		skd_ir_verify_fail(verify, inst, "is followed by PHIs");
	} else if (skd_ir_is_if(opcode) || opcode == SKD_IR_LOOP_CONST) {
		inner.joins = after;
	}
	for (SKDUint32 i = 0; i < count; i++) {
		inner.arm = i;
		skd_bitset_mark(&verify->reached, skd_ir_block_of(inst, i));
		skd_ir_verify_block(verify, skd_ir_block(fn, inst, i), inner);
	}
	if (body) {
		skd_bitset_fini(&edges);
	}
}

static void skd_ir_verify_phi(SKDIRVerify* verify, const SKDIRInst* phi, const SKDIRInst* construct,
                              SKDBool head, SKDUint32 yields)
{
	const SKDIRFunction* const fn = verify->function;
	const SKDIRValues operands = skd_ir_operands(phi);
	const SKDIROpcode opcode = skd_ir_opcode(construct);
	const SKDIRBlock* const first = skd_ir_block(fn, construct, 0);
	const SKDLength expected = head
		? first->continues + 1
		: (opcode == SKD_IR_LOOP ? first->breaks : 2);
	if (skd_slice_length(operands) != expected) {
		skd_ir_verify_fail(verify, phi, "has the wrong number of values for its edges");
	}
	for (SKDLength n = head || opcode == SKD_IR_LOOP ? 0 : 2, i = 0; i < n; i++) {
		if (!(yields >> i & 1u) && !skd_ir_is_none(skd_ir_operand(phi, i))) {
			skd_ir_verify_fail(verify, phi, "has a value from an arm that never reaches it");
		}
	}
}

static SKDBool skd_ir_verify_is_constant(const SKDIRVerify* verify, const SKDIRInst* inst,
                                         SKDLength first, SKDLength last)
{
	for (SKDLength i = first; i < last; i++) {
		const SKDUint32 value = skd_ir_index(inst, i);
		if (!skd_ir_is_literal_at(inst, i) && !skd_bitset_test(&verify->constant, value)) {
			return false;
		}
	}
	return true;
}

static SKDBool skd_ir_verify_calls_const_fn(const SKDIRVerify* verify, const SKDIRInst* inst) {
	const SKDUint32 id = skd_ir_index(inst, 0);
	if (skd_ir_opcode(inst) == SKD_IR_CALL) {
		return skd_slice_load(verify->module->functions, id)->symbol.type->as.signature.constant;
	}
	const SKDIRCallee callee = skd_slice_load(verify->function->callees, id);
	return skd_type_signature(callee.type)->as.signature.constant;
}

static SKDBool skd_ir_verify_is_compile_time(const SKDIRVerify* verify, const SKDIRInst* inst) {
	const SKDIRFunction* const fn = verify->function;
	const SKDIROpcode opcode = skd_ir_opcode(inst);
	const SKDLength count = skd_slice_length(skd_ir_operands(inst));
	if (opcode == SKD_IR_IV_CONST || skd_ir_loaded_constant(verify->module, fn, inst)) {
		return true;
	} else if (opcode == SKD_IR_CALL || opcode == SKD_IR_CALL_CONST) {
		return skd_ir_verify_calls_const_fn(verify, inst)
		    && skd_ir_verify_is_constant(verify, inst, 1, count);
	} else if (!skd_ir_evaluates(opcode)) {
		return false;
	}
	const SKDType* const type = skd_ir_value_type(fn, skd_ir_result(inst));
	return !skd_type_is_generic(type) && skd_ir_verify_is_constant(verify, inst, 0, count);
}

static void skd_ir_verify_constant(SKDIRVerify* verify, const SKDIRInst* inst) {
	const SKDIRValue result = skd_ir_result(inst);
	if (!verify->generic && !verify->has_const_ops) {
		return;
	} else if (result == SKD_IR_VALUE_NONE) {
		return;
	} else if (skd_ir_result_count(verify->module, verify->function, inst) != 1) {
		return;
	} else if (skd_ir_verify_is_compile_time(verify, inst)) {
		skd_bitset_mark(&verify->constant, result);
	}
}

static const SKDIRInst* skd_ir_verify_loop_iv(const SKDIRFunction* fn, const SKDIRInst* loop) {
	const SKDIRInsts insts = skd_ir_block(fn, loop, 0)->insts;
	const SKDIRInst* const first = skd_slice_length(insts) != 0
		? skd_slice_data(insts)->inst
		: SKD_NULLPTR;
	return first && skd_ir_opcode(first) == SKD_IR_IV_CONST ? first : SKD_NULLPTR;
}

// Calls through a function parameter pass the 'const' arguments of its function type as operands,
// and the instance pass binds them into the function it calls.
static SKDBool skd_ir_verify_passes_constants(const SKDIRVerify* verify, const SKDIRInst* inst) {
	const SKDIRCallee callee = skd_slice_load(verify->function->callees, skd_ir_index(inst, 0));
	const SKDType* const signature = skd_type_signature(callee.type);
	const SKDTypes params = skd_type_params(signature);
	SKDLength at = 1;
	if (callee.type->kind != SKD_TYPE_KIND_PARAM) {
		return true;
	}
	for skd_slice_enumerate(i, params) {
		if (skd_type_is_function(skd_slice_load(params, i))) {
			continue;
		} else if (skd_type_is_const_param_at(signature, i)
		        && !skd_ir_verify_is_constant(verify, inst, at, at + 1))
		{
			return false;
		}
		at++;
	}
	return true;
}

static void skd_ir_verify_decided(SKDIRVerify* verify, const SKDIRInst* inst,
                                  SKDIRVerifyOwners owners)
{
	const SKDIRFunction* const fn = verify->function;
	const SKDIROpcode opcode = skd_ir_opcode(inst);
	const SKDIRInst* const iv = owners.loop_const
		? skd_ir_verify_loop_iv(fn, owners.loop_const)
		: SKD_NULLPTR;
	if (opcode == SKD_IR_LOOP_CONST && !skd_ir_verify_loop_iv(fn, inst)) {
		skd_ir_verify_fail(verify, inst, "has no 'iv.const' at the top of its body");
	} else if (opcode == SKD_IR_CALL_CONST && !skd_ir_verify_passes_constants(verify, inst)) {
		skd_ir_verify_fail(verify, inst, "has a 'const' argument that is not a compile-time value");
	} else if (opcode == SKD_IR_IF_CONST && !skd_ir_verify_is_constant(verify, inst, 0, 1)) {
		skd_ir_verify_fail(verify, inst, "has a condition that is not a compile-time value");
	} else if (opcode == SKD_IR_IV_CONST && (owners.owner != owners.loop_const || iv != inst)) {
		skd_ir_verify_fail(verify, inst, "is not at the top of a 'loop.const'");
	} else if (opcode == SKD_IR_IV_CONST && !skd_ir_verify_is_constant(verify, inst, 0, 1)) {
		skd_ir_verify_fail(verify, inst, "has a start that is not a compile-time value");
	} else if (opcode == SKD_IR_LATCH_CONST
	        && (!iv || skd_ir_is_literal_at(inst, 0) || skd_ir_index(inst, 0) != skd_ir_result(iv)))
	{
		skd_ir_verify_fail(verify, inst,
			"has a first operand that is not the variable of its 'loop.const'");
	} else if (opcode == SKD_IR_LATCH_CONST && !skd_ir_verify_is_constant(verify, inst, 1, 2)) {
		skd_ir_verify_fail(verify, inst, "has a value that is not a compile-time value");
	}
}

static void skd_ir_verify_insts(SKDIRVerify* verify, const SKDIRBlock* block,
                                SKDIRVerifyOwners owners, SKDBool head)
{
	const SKDIRFunction* const fn = verify->function;
	const SKDIRInst* const owner = owners.owner;
	const SKDIRInsts insts = block->insts;
	const SKDIRInst* const last = skd_ir_block_tail(block);
	const SKDBool falls = !last || skd_ir_falls_through(fn, last);
	const SKDLength allocas = block == skd_ir_body(fn) ? skd_ir_count_allocas(block) : 0;
	const SKDIRInst* before = SKD_NULLPTR;
	const SKDIRInst* prev = SKD_NULLPTR;
	SKDUint32 yields = ~0u;
	if (block->fast >> SKD_IR_FAST_COUNT) {
		skd_ir_verify_fail(verify, owner, "has a block with unknown fast-math flags");
	} else if (falls && owner) {
		skd_ir_verify_fail(verify, owner, "has a block that doesn't end in a jump");
	} else if (falls) {
		skd_ir_verify_report(verify, "its body", "doesn't end in a jump");
	}
	for skd_slice_enumerate(i, insts) {
		const SKDIRInst* const inst = skd_slice_addr(insts, i)->inst;
		const SKDIROpcode opcode = skd_ir_opcode(inst);
		const SKDIRInst* const construct = head ? owner : before;
		if (prev && !skd_ir_falls_through(fn, prev)) {
			skd_ir_verify_fail(verify, inst, "comes after the end of its block");
		} else if (opcode == SKD_IR_ALLOCA && i >= allocas) {
			skd_ir_verify_fail(verify, inst, "isn't with the allocas at the top of the body");
		} else if (opcode == SKD_IR_PHI && !head && !before) {
			skd_ir_verify_fail(verify, inst, "isn't right after an if or loop, or first in a loop body");
		} else if (opcode == SKD_IR_PHI) {
			const SKDBool arms = !head && skd_ir_opcode_blocks(skd_ir_opcode(construct)) == 2;
			if (arms && yields == ~0u) {
				yields = skd_ir_block_yields(fn, skd_ir_block(fn, construct, 0))
				       | (SKDUint32)skd_ir_block_yields(fn, skd_ir_block(fn, construct, 1)) << 1;
			}
			skd_ir_verify_phi(verify, inst, construct, head, yields);
		} else {
			head = false;
			before = skd_ir_opcode_blocks(opcode) != 0 ? inst : SKD_NULLPTR;
			yields = ~0u;
		}
		const SKDLength joins = before == inst ? skd_ir_count_phis(block, i + 1) : 0;
		const SKDIRInsts after = { skd_slice_data(insts) + i + 1, joins };
		// Results are checked only after the nested blocks. Inside an if or loop, the results of that
		// same if or loop are not in scope yet.
		skd_ir_verify_uses(verify, inst);
		skd_ir_verify_jump(verify, inst, owners);
		skd_ir_verify_index(verify, inst, owners.region);
		if (!skd_ir_verify_counts(verify, inst)) {
			skd_ir_verify_fail(verify, inst, "has operands or results its opcode does not allow");
		} else if (opcode == SKD_IR_BARRIER && owners.region > skd_ir_index(inst, 0)) {
			skd_ir_verify_fail(verify, inst, "is in a region less uniform than its execution scope");
		}
		skd_ir_verify_decided(verify, inst, owners);
		skd_ir_verify_nested(verify, inst, owners, after);
		skd_ir_verify_defines(verify, inst);
		skd_ir_verify_constant(verify, inst);
		prev = inst;
	}
}

static void skd_ir_verify_block(SKDIRVerify* verify, const SKDIRBlock* block,
                                SKDIRVerifyOwners owners)
{
	const SKDIRFunction* const fn = verify->function;
	const SKDLength mark = skd_vec_length(verify->scope);
	SKDBool head = owners.owner && skd_ir_opcode(owners.owner) == SKD_IR_LOOP;
	for (; block; block = skd_ir_next(fn, block), head = false) {
		const SKDIRInst* const tail = skd_ir_block_tail(block);
		skd_ir_verify_insts(verify, block, owners, head);
		if (skd_ir_opcode(tail) == SKD_IR_BR) {
			skd_bitset_mark(&verify->reached, *skd_slice_data(skd_ir_operands(tail)));
		}
	}
	// Everything defined in this block goes out of scope as it closes. Nested blocks may still use
	// those values, unlike siblings or anything after the owner.
	for (SKDLength n = skd_vec_length(verify->scope), i = mark; i < n; i++) {
		skd_bitset_clear(&verify->defined, verify->scope[i]);
	}
	skd_vec_resize(verify->ctx, verify->scope, mark);
}

static void skd_ir_verify_entry(SKDIRVerify* verify, SKDIRValue arg, const SKDType* want) {
	skd_ir_verify_define(verify, SKD_NULLPTR, arg);
	if (skd_ir_verify_typeof(verify, arg) != want) {
		skd_ir_verify_report(verify, "its body",
			"has arguments of other types than its type's parameters");
	}
}

static void skd_ir_verify_args(SKDIRVerify* verify) {
	const SKDIRFunction* const fn = verify->function;
	const SKDType* const type = fn->symbol.type;
	const SKDTypes params = skd_type_params(type);
	const SKDArgs generics = skd_type_generics(type);
	const SKDLength constants = skd_type_constants(type);
	SKDLength at = constants;
	if (skd_slice_length(fn->args) != constants + skd_type_arguments(type)) {
		skd_ir_verify_report(verify, "its body", "has a different number of arguments than its type");
	}
	for (SKDLength n = skd_slice_length(generics), i = 0, j = 0; i < n; i++) {
		if (!skd_type_is_constant(skd_slice_load(generics, i))) {
			continue;
		}
		const SKDIRValue arg = skd_slice_load(fn->args, j++);
		skd_ir_verify_entry(verify, arg, skd_type_param_type(skd_slice_addr(generics, i)->type));
		skd_bitset_mark(&verify->constant, arg);
	}
	for skd_slice_enumerate(i, params) {
		if (skd_type_is_static(type, i)) {
			continue;
		}
		skd_ir_verify_entry(verify, skd_slice_load(fn->args, at++), skd_slice_load(params, i));
	}
}

static SKDBool skd_ir_verify_binding(SKDIRBinding binding, const SKDType* type, SKDIRStage stage,
                                     SKDBool output)
{
	const SKDIRBind kind = (SKDIRBind)binding.kind;
	const SKDIRBuiltin builtin = (SKDIRBuiltin)binding.number;
	if (kind >= SKD_IR_BIND_COUNT || binding.interpolate >= SKD_IR_INTERPOLATE_COUNT
	 || binding.index > (kind == SKD_IR_BIND_COLOR && binding.number == 0))
	{
		return false;
	} else if (kind == SKD_IR_BIND_BUILTIN && binding.number >= SKD_IR_BUILTIN_COUNT) {
		return false;
	} else if (kind == SKD_IR_BIND_BUILTIN && !skd_ir_builtin_typed(builtin, type)) {
		return false;
	} else if (!skd_ir_bind_allowed(kind, builtin, stage, output)) {
		return false;
	} else if (output) {
		return true;
	}
	return skd_ir_bind_set(kind) == SKD_IR_SET_NONE && type->kind != SKD_TYPE_KIND_REFERENCE
	    && !skd_type_is_handle(type);
}

static SKDBool skd_ir_verify_bindings(SKDIRVerify* verify, const SKDIRFunction* fn,
                                      SKDIRBindings bindings, SKDTypes types, SKDBool output)
{
	SKDBool apart = true;
	SKDUint32 other = 0;
	SKDLength distances = 0;
	skd_table_clear(&verify->slots);
	for skd_slice_enumerate(i, bindings) {
		const SKDIRBinding binding = skd_slice_load(bindings, i);
		const SKDIRBind kind = (SKDIRBind)binding.kind;
		const SKDIRBuiltin builtin = (SKDIRBuiltin)binding.number;
		const SKDType* const type = skd_slice_load(types, i);
		const SKDBool fits = skd_ir_verify_binding(binding, type, (SKDIRStage)fn->stage, output);
		if (fits && kind == SKD_IR_BIND_BUILTIN && skd_ir_builtin_length(builtin) != 0) {
			distances += skd_type_length(type);
		}
		if (!fits || distances > SKD_IR_DISTANCE_LIMIT) {
			skd_ir_verify_fail(verify, SKD_NULLPTR, "don't fit the function's stage and type");
		}
		const SKDUint32 slot = binding.number + binding.index;
		if (!skd_ir_bind_occupy(verify->ctx, &verify->slots, kind, slot, type, i, &other)) {
			apart = false;
		}
	}
	return apart;
}

static SKDBool skd_ir_verify_is_space(const SKDType* type) {
	return (type->kind != SKD_TYPE_KIND_PARAM || type->as.param.bound < SKD_BOUND_COUNT)
	    && skd_type_is_space(type);
}

static SKDBool skd_ir_verify_count(SKDArg arg, SKDUint64 least, SKDUint64 most) {
	const SKDUint64 count = skd_arg_count(arg);
	if (!skd_arg_known(arg)) {
		return skd_type_counts(arg.type);
	}
	return arg.type == &SKD_TYPE_U32 && skd_slice_length(arg.value) == 1 && count >= least
	    && count <= most;
}

static SKDBool skd_ir_verify_leaves(const SKDType* type, const SKDUint64* values, SKDLength* at) {
	const SKDType* const scalar = skd_type_underlying(type);
	if (scalar->kind == SKD_TYPE_KIND_SCALAR) {
		const SKDUint64 value = values[(*at)++];
		return skd_ir_literal_imm(scalar, skd_ir_literal_of(scalar, value)) == value;
	}
	for (SKDLength n = skd_type_length(type), i = 0; i < n; i++) {
		if (!skd_ir_verify_leaves(skd_type_member(type, i), values, at)) {
			return false;
		}
	}
	return true;
}

static SKDBool skd_ir_verify_inputs(const SKDType* type) {
	SKDUint32 context = 0;
	for skd_slice_enumerate(i, type->parts) {
		if (skd_type_input(type, i, &context) && (context >= SKD_IR_CONTEXT_COUNT
		 || !skd_ir_context_typed((SKDIRContext)context, skd_slice_load(type->parts, i))))
		{
			return false;
		}
	}
	return true;
}

static SKDBool skd_ir_verify_feature(const SKDType* type) {
	for skd_slice_each(const SKDType* const, part, type->parts) {
		const SKDTypeKind kind = (*part)->kind;
		const SKDBool flag = kind == SKD_TYPE_KIND_SCALAR
		                  && (*part)->as.scalar.kind == SKD_SCALAR_KIND_BOOL;
		if (!flag && kind != SKD_TYPE_KIND_ENUM && kind != SKD_TYPE_KIND_DOMAIN) {
			return false;
		}
	}
	return true;
}

static SKDBool skd_ir_verify_param_type(const SKDType* param) {
	const SKDLength n = skd_slice_length(param->parts);
	if (n == 0) {
		return true;
	} else if (n != 1 || param->as.param.bound != SKD_BOUND_ANY) {
		return false;
	}
	const SKDType* const held = skd_type_param_type(param);
	if (held->kind == SKD_TYPE_KIND_SIGNATURE) {
		return true;
	}
	return !skd_type_is_generic(held) && skd_const_bounded(held) && held->leaves != 0
	    && held->kind != SKD_TYPE_KIND_FUNCTION && held->kind != SKD_TYPE_KIND_REFERENCE
	    && held->kind != SKD_TYPE_KIND_TUPLE;
}

static SKDBool skd_ir_verify_values(const SKDType* param) {
	const SKDRanges values = param->as.param.values;
	const SKDLength count = skd_slice_length(values);
	if (count > SKD_TYPE_SPANS || (count != 0 && !skd_type_counts(param))) {
		return false;
	}
	for (SKDLength i = 0; i < count; i++) {
		const SKDRange range = skd_slice_load(values, i);
		if (range.low > range.high || range.high > 0xffffffffu
		 || (i != 0 && skd_slice_addr(values, i - 1)->high + 1 >= range.low))
		{
			return false;
		}
	}
	return true;
}

static SKDBool skd_ir_verify_range(SKDScalarType scalar, SKDRange range) {
	if (scalar.kind != SKD_SCALAR_KIND_FLOAT) {
		return skd_type_domain_compare(scalar, range.high, range.low) >= 0;
	}
	return range.low == range.high && !skd_f32_is_nan((SKDUint32)range.low)
	    && (skd_f32_from_bits((SKDUint32)range.low) != 0.0f || range.low == 0);
}

static SKDBool skd_ir_verify_domain(const SKDType* domain) {
	const SKDType* const underlying = *skd_slice_data(domain->parts);
	const SKDRanges ranges = domain->as.domain.ranges;
	const SKDUint64* const positions = domain->as.domain.positions;
	SKDScalarType scalar;
	if (underlying->kind != SKD_TYPE_KIND_SCALAR || skd_slice_length(ranges) == 0 || positions[0] != 0
	 || !skd_ir_verify_of(underlying, SKD_IR_VERIFY_INT | SKD_IR_VERIFY_FLOAT, &scalar))
	{
		return false;
	}
	const SKDBool real = scalar.kind == SKD_SCALAR_KIND_FLOAT;
	for skd_slice_enumerate(i, ranges) {
		const SKDRange range = skd_slice_load(ranges, i);
		const SKDRange last = skd_slice_load(ranges, i ? i - 1 : 0);
		const SKDUint64 low = skd_ir_literal_imm(underlying, skd_ir_literal_of(underlying, range.low));
		const SKDIROperand operand = skd_ir_literal_of(underlying, range.high);
		const SKDUint64 high = skd_ir_literal_imm(underlying, operand);
		const SKDBool after = i == 0
		                   || (skd_type_domain_compare(scalar, last.high, range.low) < 0
		                    && (real || last.high + 1 != range.low));
		const SKDBool valid = skd_ir_verify_range(scalar, range);
		const SKDUint64 span = real ? 1 : range.high - range.low + 1;
		const SKDUint64 next = skd_type_domain_advance(positions[i], span);
		if (low != range.low || high != range.high || !after || !valid || positions[i + 1] != next) {
			return false;
		}
	}
	return true;
}

static SKDBool skd_ir_verify_order(const SKDType* enumeration) {
	const SKDEnumerator* const enums = skd_slice_data(enumeration->as.enumeration.enums);
	const SKDUint32* const order = enumeration->as.enumeration.order;
	for (SKDLength n = skd_slice_length(enumeration->as.enumeration.enums), i = 0; i < n; i++) {
		const SKDUint32 last = order[i ? i - 1 : 0];
		const SKDUint32 at = order[i];
		if (at >= n || (i != 0 && (enums[last].value > enums[at].value
		                        || (enums[last].value == enums[at].value && last >= at))))
		{
			return false;
		}
	}
	return true;
}

static SKDBool skd_ir_verify_texel(const SKDType* type) {
	const SKDUint32 kinds = skd_type_kinds(type);
	return (type->kind == SKD_TYPE_KIND_SCALAR || type->kind == SKD_TYPE_KIND_PARAM) && kinds != 0
	    && (kinds & SKD_IR_VERIFY_BOOL) == 0;
}

static SKDBool skd_ir_verify_kind(const SKDType* type) {
	const SKDType* const* const p = skd_slice_data(type->parts);
	const SKDArg* const a = skd_slice_data(type->args);
	const SKDLength n = skd_slice_length(type->parts);
	const SKDLength m = skd_slice_length(type->args);
	const SKDBool listed = type->kind == SKD_TYPE_KIND_STRUCT || type->kind == SKD_TYPE_KIND_SIGNATURE
	                    || type->kind == SKD_TYPE_KIND_FUNCTION;
	const SKDBool counted = type->kind == SKD_TYPE_KIND_VECTOR || type->kind == SKD_TYPE_KIND_MATRIX
	                     || type->kind == SKD_TYPE_KIND_ARRAY;
	const SKDLength want = type->kind == SKD_TYPE_KIND_IMAGE ? 2 : counted;
	if (!listed && m != want) {
		return false;
	}
	switch (type->kind) {
	case SKD_TYPE_KIND_SCALAR: {
		SKDScalarType have;
		SKDUint32 c = 0;
		SKDUint32 r = 0;
		if (n != 0) {
			return false;
		}
		for (SKDLength i = 0; skd_type_builtin_at(i, &have, &c, &r); i++) {
			if (skd_type_scalar_equal(have, type->as.scalar) && c == 0 && r == 1) {
				return true;
			}
		}
		return false;
	}
	case SKD_TYPE_KIND_SAMPLER: case SKD_TYPE_KIND_ACCELERATION: case SKD_TYPE_KIND_RAYQUERY:
		return n == 0;
	case SKD_TYPE_KIND_SPACE: return n == 0 && type->as.space < SKD_SPACE_COUNT;
	case SKD_TYPE_KIND_PARAM:
		return skd_ir_verify_param_type(type) && skd_ir_verify_values(type)
		    && type->as.param.bound < SKD_BOUND_COUNT && skd_string_length(type->as.param.name) != 0;
	case SKD_TYPE_KIND_FUNCTION:
		return n != 0 && p[0]->kind == SKD_TYPE_KIND_SIGNATURE
		    && skd_slice_length(skd_type_generics(p[0])) == 0
		    && skd_string_length(type->as.function) != 0;
	case SKD_TYPE_KIND_VECTOR:
		return n == 1 && skd_ir_verify_count(a[0], 2, 4)
		    && (p[0]->kind == SKD_TYPE_KIND_SCALAR
		     || (p[0]->kind == SKD_TYPE_KIND_PARAM && skd_type_kinds(p[0]) != 0));
	case SKD_TYPE_KIND_MATRIX:
		return n == 1 && p[0]->kind == SKD_TYPE_KIND_VECTOR && skd_ir_verify_count(a[0], 2, 4)
		    && skd_type_kinds(p[0]) == SKD_IR_VERIFY_FLOAT;
	case SKD_TYPE_KIND_ARRAY: return n == 1 && skd_ir_verify_count(a[0], 0, 0xffffffffu);
	case SKD_TYPE_KIND_TABLE:
		return n == 2 && (p[0]->kind == SKD_TYPE_KIND_ENUM
		               || (p[0]->kind == SKD_TYPE_KIND_DOMAIN
		                && skd_type_domain_count(p[0]) <= 0xffffffffu))
		    && skd_type_key_count(p[0]) != 0;
	case SKD_TYPE_KIND_ENUM:
		return n == 1 && skd_ir_verify_lanes_of(p[0], SKD_IR_VERIFY_INT, 1)
		    && skd_ir_verify_order(type);
	case SKD_TYPE_KIND_DOMAIN: return n == 1 && skd_ir_verify_domain(type);
	case SKD_TYPE_KIND_STRUCT:
		return (!skd_type_is_generic(type) || m != 0) && skd_ir_verify_inputs(type)
		    && (!skd_type_is_feature(type) || skd_ir_verify_feature(type));
	case SKD_TYPE_KIND_REFERENCE:
		return n == 2 && p[0]->kind != SKD_TYPE_KIND_REFERENCE
		    && (!skd_type_in(type, SKD_SPACE_IMAGE) || skd_ir_verify_texel(p[0]));
	case SKD_TYPE_KIND_SIGNATURE: {
		const SKDLength arity = type->as.signature.arity;
		return n != 0 && arity <= n - 1 && arity <= SKD_IR_PARAMS
		    && type->as.signature.contexts <= arity
		    && (arity >= 64 || type->as.signature.consts >> arity == 0);
	}
	case SKD_TYPE_KIND_TUPLE: return n <= SKD_IR_LIMIT;
	case SKD_TYPE_KIND_IMAGE: {
		const SKDImageType* const image = &type->as.image;
		if (n != 1) {
			return false;
		}
		const SKDUint64 samples = skd_arg_count(a[1]);
		const SKDBool power = (samples & (samples - 1)) == 0;
		const SKDBool layering = image->layered
			? image->dimensions != 3 && skd_ir_verify_count(a[0], 0, 0x7fffffff)
			: skd_arg_known(a[0]) && skd_ir_verify_count(a[0], 0, 0);
		const SKDBool sampling = image->multisampled
			? image->dimensions == 2 && image->kind != SKD_IMAGE_SAMPLED
			  && skd_ir_verify_count(a[1], 0, SKD_IR_SAMPLE_LIMIT) && power
			: skd_arg_known(a[1]) && skd_ir_verify_count(a[1], 0, 0);
		const SKDBool texel = skd_ir_verify_texel(p[0])
		                   && (p[0]->kind != SKD_TYPE_KIND_SCALAR || p[0]->as.scalar.bits == 32);
		return texel && image->dimensions >= 1 && (image->dimensions <= 3 || image->dimensions == 6)
		    && image->kind <= SKD_IMAGE_TEXTURE && layering && sampling;
	}
	default: return false;
	}
}

static SKDBool skd_ir_verify_type(SKDIRVerify* verify, const SKDType* type, SKDBool top);

static SKDBool skd_ir_verify_unique(SKDIRVerify* verify, const SKDType* type) {
	SKDString name;
	SKDUint32 found = 0;
	if (type->kind == SKD_TYPE_KIND_ENUM) {
		name = type->as.enumeration.name;
	} else if (type->kind == SKD_TYPE_KIND_DOMAIN) {
		name = type->as.domain.name;
	} else if (type->kind == SKD_TYPE_KIND_STRUCT && skd_slice_length(type->args) == 0) {
		name = type->as.structure.name;
	} else {
		return true;
	}
	if (skd_set_find(skd_string, &verify->nominals, name, &found)) {
		return false;
	}
	skd_set_insert(verify->ctx, skd_string, &verify->nominals, name);
	return true;
}

static SKDBool skd_ir_verify_arg(SKDIRVerify* verify, const SKDType* type, SKDLength index) {
	const SKDArg arg = skd_slice_load(type->args, index);
	const SKDTypeKind kind = type->kind;
	const SKDBool counted = kind != SKD_TYPE_KIND_STRUCT && kind != SKD_TYPE_KIND_SIGNATURE
	                     && kind != SKD_TYPE_KIND_FUNCTION;
	SKDLength at = 0;
	if (!skd_ir_verify_type(verify, arg.type, false)) {
		return false;
	} else if (counted) {
		return skd_arg_known(arg) || skd_type_counts(arg.type);
	} else if (!skd_arg_known(arg)) {
		return arg.type->kind != SKD_TYPE_KIND_SIGNATURE && arg.type->kind != SKD_TYPE_KIND_TUPLE;
	}
	return !skd_type_is_generic(arg.type) && skd_const_bounded(arg.type)
	    && skd_slice_length(arg.value) == arg.type->leaves
	    && skd_ir_verify_leaves(arg.type, skd_slice_data(arg.value), &at);
}

// Every part of a type is visited. Types loaded from an image are not to be trusted. Any of them
// can be null, garbage, or even contain itself. Shared types are checked the first time they are
// seen.
static SKDBool skd_ir_verify_laid_out(const SKDType* type) {
	const SKDLayoutRule rule = skd_type_layout(type);
	if (rule == SKD_LAYOUT_NONE) {
		return true;
	} else if (type->as.structure.flags & SKD_STRUCT_BOUND) {
		return false;
	}
	for skd_slice_each(const SKDType* const, part, type->parts) {
		const SKDType* const leaf = skd_type_unarray(*part);
		if (leaf->kind == SKD_TYPE_KIND_STRUCT && skd_type_layout(leaf) != rule) {
			return false;
		} else if (!skd_layout_fits(*part, rule)) {
			return false;
		}
	}
	return true;
}

static SKDBool skd_ir_verify_type(SKDIRVerify* verify, const SKDType* type, SKDBool top) {
	const SKDLength idx = skd_vec_length(verify->types.values);
	SKDUint32 found = 0;
	if (!type || type->depth > SKD_TYPE_DEPTH || type->size > SKD_TYPE_SIZE_LIMIT
	 || (top && (skd_type_is_const_param(type) || skd_ir_verify_is_space(type))))
	{
		return false;
	} else if (skd_map_find(skd_pointer, &verify->types, type, &found)) {
		return verify->types.values[found];
	}
	skd_map_insert(verify->ctx, skd_pointer, &verify->types, type, false);
	if (!skd_ir_verify_unique(verify, type) || !skd_ir_verify_laid_out(type)) {
		return false;
	} else if (type->kind == SKD_TYPE_KIND_SIGNATURE
	        && type->as.signature.arity >= skd_slice_length(type->parts))
	{
		return false;
	}
	for skd_slice_enumerate(i, type->parts) {
		const SKDType* const part = skd_slice_load(type->parts, i);
		const SKDBool param = (type->kind == SKD_TYPE_KIND_SIGNATURE && i != 0
		                    && i <= type->as.signature.arity)
		                   || (skd_type_is_function(type) && i == 0);
		const SKDBool referred = type->kind == SKD_TYPE_KIND_REFERENCE && i == 1;
		if (!skd_ir_verify_type(verify, part, false)
		 || (part->kind == SKD_TYPE_KIND_SIGNATURE && !param)
		 || (part->kind == SKD_TYPE_KIND_TUPLE && (type->kind != SKD_TYPE_KIND_SIGNATURE || i != 0))
		 || skd_type_is_const_param(part) || skd_ir_verify_is_space(part) != referred)
		{
			return false;
		}
	}
	for skd_slice_enumerate(i, type->args) {
		if (!skd_ir_verify_arg(verify, type, i)) {
			return false;
		}
	}
	const SKDBool valid = skd_ir_verify_kind(type);
	verify->types.values[idx] = valid;
	return valid;
}

static SKDBool skd_ir_verify_in_scope(SKDIRVerify* verify, const SKDType* type, SKDArgs generics) {
	SKDUint32 found = 0;
	if (!skd_type_is_generic(type) || skd_set_find(skd_pointer, &verify->scoped, type, &found)) {
		return true;
	}
	skd_set_insert(verify->ctx, skd_pointer, &verify->scoped, type);
	if (type->kind == SKD_TYPE_KIND_PARAM) {
		return type->as.param.index < skd_slice_length(generics)
		    && skd_slice_addr(generics, type->as.param.index)->type == type;
	}
	for skd_slice_each(const SKDType* const, elem, type->parts) {
		if (!skd_ir_verify_in_scope(verify, *elem, generics)) {
			return false;
		}
	}
	for skd_slice_each(const SKDArg, elem, type->args) {
		if (!skd_ir_verify_in_scope(verify, elem->type, generics)) {
			return false;
		}
	}
	return true;
}

static SKDBool skd_ir_verify_generics(SKDIRVerify* verify, const SKDType* type) {
	const SKDArgs generics = skd_type_generics(type);
	skd_set_clear(&verify->scoped);
	for skd_slice_enumerate(i, generics) {
		const SKDArg param = skd_slice_load(generics, i);
		if (skd_arg_known(param) || param.type->kind != SKD_TYPE_KIND_PARAM
		 || param.type->as.param.index != i)
		{
			return false;
		}
	}
	return skd_ir_verify_in_scope(verify, type, generics);
}

static SKDBool skd_ir_verify_function_generics(SKDIRVerify* verify, const SKDIRFunction* fn) {
	const SKDArgs generics = skd_type_generics(fn->symbol.type);
	if (!verify->generic && !skd_type_is_generic(fn->symbol.type)) {
		return true;
	} else if (!verify->generic && fn->opcode == SKD_IR_NOP) {
		return false;
	} else if (!skd_ir_verify_generics(verify, fn->symbol.type)) {
		return false;
	}
	for (SKDLength n = skd_slice_length(fn->values), i = 1; i < n; i++) {
		if (!skd_ir_verify_in_scope(verify, skd_slice_addr(fn->values, i)->type, generics)) {
			return false;
		}
	}
	for skd_slice_each(const SKDIRCallee, elem, fn->callees) {
		if (!skd_ir_verify_in_scope(verify, elem->type, generics)) {
			return false;
		}
	}
	return true;
}

static SKDBool skd_ir_verify_param_arg(const SKDType* param, SKDArg bound) {
	const SKDRanges values = param->as.param.values;
	const SKDUint64 count = skd_arg_count(bound);
	if (!skd_type_is_const_param(param)) {
		return !skd_arg_known(bound);
	} else if (!skd_arg_known(bound)) {
		return skd_type_param_type(bound.type) == skd_type_param_type(param);
	} else if (!skd_type_counts(param)) {
		return bound.type == skd_type_param_type(param);
	} else if (bound.type != &SKD_TYPE_U32 || count > 0xffffffffu) {
		return false;
	} else if (skd_slice_length(values) == 0) {
		return true;
	}
	for skd_slice_each(const SKDRange, range, values) {
		if (count >= range->low && count <= range->high) {
			return true;
		}
	}
	return false;
}

static SKDBool skd_ir_verify_binds(SKDIRVerify* verify, const SKDType* pattern, const SKDType* type)
{
	const SKDArgs generics = skd_type_generics(pattern);
	skd_vec_resize(verify->ctx, verify->bindings, skd_slice_length(generics));
	for skd_slice_enumerate(i, generics) {
		verify->bindings[i] = skd_arg_of(SKD_NULLPTR);
	}
	if (!skd_type_deduce(verify->ctx, pattern, type, verify->bindings)) {
		return false;
	}
	for skd_slice_enumerate(i, generics) {
		const SKDType* const param = skd_slice_addr(generics, i)->type;
		const SKDArg bound = verify->bindings[i];
		if (!bound.type || !skd_arg_allows(param, bound) || !skd_ir_verify_param_arg(param, bound)) {
			return false;
		} else if (!skd_type_is_function(param)) {
			continue;
		}
		const SKDType* const have = skd_type_signature(bound.type);
		if (!skd_type_deduce(verify->ctx, skd_type_signature(param), have, verify->bindings)) {
			return false;
		}
	}
	return true;
}

static SKDBool skd_ir_verify_signed(const SKDType* type, const SKDType* instance) {
	const SKDTypes params = skd_type_params(type);
	const SKDTypes wanted = skd_type_params(instance);
	SKDLength at = 0;
	if (skd_slice_length(params) != skd_type_arguments(instance)
	 || skd_type_result(type) != skd_type_result(instance))
	{
		return false;
	}
	for skd_slice_enumerate(i, wanted) {
		if (skd_type_is_static(instance, i)) {
			continue;
		} else if (skd_slice_load(params, at) != skd_slice_load(wanted, i)) {
			return false;
		}
		at++;
	}
	return true;
}

static SKDBool skd_ir_verify_is_unqualified(SKDString name) {
	return skd_string_length(name) != 0 && skd_string_index(name, ':') == skd_string_length(name);
}

static SKDBool skd_ir_verify_imported(const SKDIRVerify* verify, SKDString name) {
	const SKDLength split = skd_string_index(name, ':');
	const SKDString rest = skd_string_drop(name, split);
	const SKDString module = skd_string_slice(name, 0, split);
	const SKDString tail = skd_string_drop(rest, 2);
	SKDUint32 found = 0;
	return skd_string_begins(rest, SKD_STRING("::")) && skd_ir_verify_is_unqualified(tail)
	    && skd_set_find(skd_string, &verify->imports, module, &found);
}

static SKDBool skd_ir_verify_file(const SKDIRVerify* verify, SKDUint32 file) {
	return file == SKD_IR_FILE_NONE || file < skd_slice_length(verify->module->files);
}

static SKDBool skd_ir_verify_writes_depth(const SKDIRFunction* fn) {
	for skd_slice_each(const SKDIRBinding, binding, fn->outputs) {
		if (binding->kind == SKD_IR_BIND_BUILTIN && binding->number == SKD_IR_BUILTIN_DEPTH) {
			return true;
		}
	}
	return false;
}

static void skd_ir_verify_header(SKDIRVerify* verify) {
	const SKDIRModule* const module = verify->module;
	verify->owner = module->name;
	if (skd_string_length(module->name) != 0 && !skd_ir_verify_is_unqualified(module->name)) {
		skd_ir_verify_report(verify, "its module name", "is qualified");
	}
	for skd_slice_each(const SKDString, elem, module->imports) {
		verify->owner = *elem;
		if (!skd_ir_verify_is_unqualified(*elem)) {
			skd_ir_verify_report(verify, "an import", "is not a plain module name");
		}
		skd_set_insert(verify->ctx, skd_string, &verify->imports, *elem);
	}
	for skd_slice_each(const SKDType* const, elem, module->named) {
		if (!skd_ir_verify_type(verify, *elem, true)) {
			skd_ir_verify_report(verify, "its type table", "has a type that is damaged");
		}
	}
	for skd_slice_each(const SKDIRAlias, alias, module->aliases) {
		const SKDIRSymbol* const symbol = &alias->symbol;
		const SKDType* const type = symbol->type;
		verify->owner = symbol->name;
		if (!skd_ir_verify_is_unqualified(symbol->name)) {
			skd_ir_verify_report(verify, "an exported type", "has no plain name");
		} else if (!skd_ir_verify_type(verify, type, true)
		        || (skd_type_is_generic(type) && (type->kind != SKD_TYPE_KIND_STRUCT
		         || !skd_ir_verify_generics(verify, type))))
		{
			skd_ir_verify_report(verify, "an exported type", "is damaged");
		} else if (!skd_ir_verify_file(verify, symbol->file)) {
			skd_ir_verify_report(verify, "an exported type's file", "is none in the file table");
		}
	}
}

static SKDBool skd_ir_verify_instance(SKDIRVerify* verify, const SKDIRFunction* fn) {
	const SKDIRFunctions templates = verify->module->templates;
	const SKDType* const instance = fn->instance;
	if ((fn->template_id == SKD_IR_TEMPLATE_NONE) != !instance) {
		return false;
	} else if (!instance) {
		return true;
	} else if (fn->template_id >= skd_slice_length(templates)) {
		return false;
	} else if (!skd_ir_verify_type(verify, instance, true) || skd_type_is_generic(instance)) {
		return false;
	}
	const SKDType* const pattern = skd_slice_load(templates, fn->template_id)->symbol.type;
	return skd_ir_verify_binds(verify, pattern, instance)
	    && skd_ir_verify_signed(fn->symbol.type, instance);
}

static void skd_ir_verify_signature(SKDIRVerify* verify, const SKDIRFunction* fn) {
	const SKDIRValueInfos values = fn->values;
	const SKDBool primitive = fn->opcode != SKD_IR_NOP || fn->intrinsic != SKD_IR_INTRINSIC_NONE;
	const SKDType* const signature = fn->symbol.type;
	verify->owner = fn->symbol.name;
	if (fn->symbol.linkage > SKD_IR_LINKAGE_IMPORT) {
		skd_ir_verify_report(verify, "its linkage", "is none that exists");
	} else if (fn->opcode >= SKD_IR_CALL) {
		skd_ir_verify_report(verify, "its opcode", "is none a function can be lowered to");
	} else if (fn->scope > SKD_IR_SCOPE_THREAD) {
		skd_ir_verify_report(verify, "its scope", "is none that exists");
	} else if (!skd_ir_verify_file(verify, fn->symbol.file)) {
		skd_ir_verify_report(verify, "its file", "is none in the file table");
	} else if (fn->stage >= SKD_IR_STAGE_COUNT) {
		skd_ir_verify_report(verify, "its stage", "is none that exists");
	} else if ((fn->stages & ~SKD_IR_STAGE_ALL) != 0
	        || (fn->stage != SKD_IR_STAGE_NONE && (fn->stages >> fn->stage & 1u) == 0))
	{
		skd_ir_verify_report(verify, "its stages", "name one that doesn't exist, or leave out its own");
	} else if (fn->modes >= SKD_IR_MODE_DEPTH_LESS * 2 || skd_ir_depth(fn) >= SKD_IR_DEPTH_COUNT) {
		skd_ir_verify_report(verify, "its modes", "include one that doesn't exist");
	} else if (fn->modes != 0 && fn->stage != SKD_IR_STAGE_FRAGMENT) {
		skd_ir_verify_report(verify, "its modes", "are only allowed on a fragment entry point");
	} else if (skd_ir_depth(fn) != SKD_IR_DEPTH_ANY && !skd_ir_verify_writes_depth(fn)) {
		skd_ir_verify_report(verify, "its modes", "limit a depth it doesn't write");
	} else if (fn->inlining > SKD_IR_INLINE_ALWAYS) {
		skd_ir_verify_report(verify, "its inlining", "is none that exists");
	} else if (fn->method > 1) {
		skd_ir_verify_report(verify, "its method flag", "is neither set nor clear");
	} else if (fn->intrinsic >= SKD_IR_INTRINSIC_COUNT
	        || (skd_ir_intrinsic_is_constant((SKDIRIntrinsic)fn->intrinsic) && !verify->generic))
	{
		skd_ir_verify_report(verify, "its intrinsic", "is none that exists, or not a template's");
	} else if (verify->generic
	        && (fn->stage != SKD_IR_STAGE_NONE || fn->opcode != SKD_IR_NOP || fn->instance))
	{
		skd_ir_verify_report(verify, "it", "is a template and an entry point, primitive, or instance");
	} else if (!fn->instance
	        && !skd_ir_body(fn) != (primitive || fn->symbol.linkage == SKD_IR_LINKAGE_IMPORT))
	{
		skd_ir_verify_report(verify, "its body",
			"is there for a primitive or an import, or missing for anything else");
	} else if (fn->symbol.linkage == SKD_IR_LINKAGE_IMPORT
	        && !skd_ir_verify_imported(verify, fn->symbol.name))
	{
		skd_ir_verify_report(verify, "its name", "isn't qualified by a module it imports");
	} else if (!skd_ir_verify_type(verify, signature, true)
	        || signature->kind != SKD_TYPE_KIND_SIGNATURE)
	{
		skd_ir_verify_report(verify, "its type", "is damaged or not a function's");
	} else if (skd_ir_intrinsic_is_constant((SKDIRIntrinsic)fn->intrinsic)
	        && (skd_slice_length(skd_type_generics(signature)) != 1
	         || skd_slice_length(skd_type_params(signature)) != 0
	         || skd_type_result(signature) != &SKD_TYPE_U32))
	{
		skd_ir_verify_report(verify, "its type", "isn't an intrinsic's, 'fn[T]() -> u32'");
	} else if (fn->method
	        && (fn->stage != SKD_IR_STAGE_NONE || skd_slice_length(skd_type_params(signature)) == 0))
	{
		skd_ir_verify_report(verify, "it", "is a method and an entry point, or has no receiver");
	} else if (!skd_ir_verify_instance(verify, fn)) {
		skd_ir_verify_report(verify, "its instance", "doesn't fit its template");
	} else if (!verify->generic && skd_slice_length(fn->callees) != 0) {
		skd_ir_verify_report(verify, "its calls of templates", "are only allowed in a template");
	}
	for (SKDLength n = skd_slice_length(values), i = 1; i < n; i++) {
		const SKDType* const type = skd_slice_addr(values, i)->type;
		const SKDBool passed = type && skd_type_is_const_param(type);
		const SKDBool open = type && !verify->generic && skd_type_is_generic(type);
		if (!skd_ir_verify_type(verify, type, !passed) || open) {
			skd_ir_verify_report_at(verify, "values", "include one whose type is damaged,", i);
		}
	}
	for skd_slice_each(const SKDIRCallee, elem, fn->callees) {
		if (!skd_ir_verify_type(verify, elem->type, true)) {
			skd_ir_verify_report(verify, "its calls of templates", "include one whose type is damaged");
		}
	}
	if (!skd_ir_verify_function_generics(verify, fn)) {
		skd_ir_verify_report(verify, "its type",
			"has generic parameters that are not its own, or is generic and not a primitive");
	}
}

static SKDBool skd_ir_verify_binding_counts(const SKDIRFunction* fn) {
	const SKDType* const result = skd_type_result(fn->symbol.type);
	const SKDLength n_inputs = skd_slice_length(fn->inputs);
	const SKDLength n_outputs = skd_slice_length(fn->outputs);
	if (fn->stage == SKD_IR_STAGE_NONE) {
		return n_inputs == 0 && n_outputs == 0;
	} else if (n_inputs != skd_slice_length(skd_type_params(fn->symbol.type))) {
		return false;
	} else if (skd_type_length(result) != n_outputs) {
		return false;
	}
	return result->kind == SKD_TYPE_KIND_STRUCT
	    || (result->kind == SKD_TYPE_KIND_TUPLE && n_outputs == 0);
}

static void skd_ir_verify_function(SKDIRVerify* verify, const SKDIRFunction* fn) {
	SKDContext* const ctx = verify->ctx;
	const SKDLength count = skd_slice_length(fn->values);
	const SKDTypes params = skd_type_params(fn->symbol.type);
	const SKDType* const result = skd_type_result(fn->symbol.type);
	SKDIRVerifyOwners owners;
	skd_memory_fill(&owners, 0, sizeof owners);
	owners.region = fn->stage != SKD_IR_STAGE_NONE ? (SKDUint32)SKD_IR_SCOPE_WORKGROUP : fn->scope;
	verify->function = fn;
	verify->owner = fn->symbol.name;
	if (!skd_ir_verify_binding_counts(fn)) {
		skd_ir_verify_fail(verify, SKD_NULLPTR, "don't fit the function's stage and type");
	}
	const SKDBool in = skd_ir_verify_bindings(verify, fn, fn->inputs, params, false);
	const SKDBool out = skd_ir_verify_bindings(verify, fn, fn->outputs, result->parts, true);
	if (!in) {
		skd_ir_verify_report(verify, "its inputs", "bind two values to one slot");
	} else if (!out) {
		skd_ir_verify_report(verify, "its outputs", "bind two values to one slot");
	} else if (!skd_ir_body(fn)) {
		return;
	} else if (count == 0) {
		skd_ir_verify_report(verify, "values", "lack value 0 for none");
	}
	SKDArena* const scratch = skd_acquire_scratch(ctx);
	verify->allocator = &scratch->allocator;
	const SKDLength blocks = skd_slice_length(fn->blocks);
	skd_bitset_init(ctx, &verify->defined, verify->allocator, count);
	skd_bitset_init(ctx, &verify->ever, verify->allocator, count);
	skd_bitset_init(ctx, &verify->owned, verify->allocator, blocks);
	skd_bitset_init(ctx, &verify->reached, verify->allocator, blocks);
	skd_bitset_init(ctx, &verify->constant, verify->allocator, count);
	skd_ir_verify_encodings(verify);
	skd_ir_verify_args(verify);
	skd_ir_verify_block(verify, skd_ir_body(fn), owners);
	if (!skd_bitset_test_range(&verify->reached, 1, blocks - 1)) {
		skd_ir_verify_report(verify, "its blocks", "include one outside its body");
	}
	// Check that every value with an instruction recorded for it is one of the results of that
	// instruction.
	for skd_slice_enumerate(i, fn->values) {
		if (skd_slice_addr(fn->values, i)->def && !skd_bitset_test(&verify->ever, i)) {
			skd_ir_verify_report_at(verify, "values",
				"include one whose record names an instruction that doesn't define it,", i);
		}
	}
	skd_release_scratch(ctx, scratch);
}

static void skd_ir_verify_acyclic(SKDIRVerify* verify, SKDUint8* visits, SKDLength* next,
                                  SKDUint32* stack)
{
	for (SKDLength n = skd_slice_length(verify->module->functions), i = 0; i < n; i++) {
		SKDLength depth = 0;
		if (visits[i] == SKD_IR_VERIFY_NEW) {
			visits[i] = SKD_IR_VERIFY_OPEN;
			next[i] = verify->starts[i];
			stack[depth++] = (SKDUint32)i;
		}
		while (depth != 0) {
			const SKDUint32 fn = stack[depth - 1];
			if (next[fn] == verify->starts[fn + 1]) {
				visits[fn] = SKD_IR_VERIFY_DONE;
				depth--;
				continue;
			}
			const SKDUint32 callee = verify->calls[next[fn]++];
			if (callee >= n) {
				continue;
			} else if (visits[callee] == SKD_IR_VERIFY_OPEN) {
				verify->owner = skd_slice_load(verify->module->functions, fn)->symbol.name;
				skd_ir_verify_report(verify, "call", "makes a cycle of calls and recursion is not allowed");
			} else if (visits[callee] == SKD_IR_VERIFY_NEW) {
				visits[callee] = SKD_IR_VERIFY_OPEN;
				next[callee] = verify->starts[callee];
				stack[depth++] = callee;
			}
		}
	}
}

// The bound globals an entry reaches through its calls must fit its stage and not share a slot.
static void skd_ir_verify_reach(SKDIRVerify* verify, SKDUint32 entry, SKDUint8* visits,
                                SKDUint32* stack)
{
	const SKDIRModule* const module = verify->module;
	const SKDLength n_functions = skd_slice_length(module->functions);
	const SKDIRStage stage = (SKDIRStage)skd_slice_load(module->functions, entry)->stage;
	SKDLength depth = 0;
	SKDUint32 other = 0;
	skd_memory_fill(visits, 0, n_functions + skd_slice_length(module->globals));
	skd_table_clear(&verify->slots);
	visits[entry] = 1;
	stack[depth++] = entry;
	while (depth != 0) {
		const SKDUint32 fn = stack[--depth];
		for (SKDLength i = verify->starts[fn]; i < verify->starts[fn + 1]; i++) {
			const SKDUint32 next = verify->calls[i];
			if (visits[next]) {
				continue;
			}
			visits[next] = 1;
			if (next < n_functions) {
				stack[depth++] = next;
				continue;
			}
			const SKDUint32 id = next - (SKDUint32)n_functions;
			const SKDIRGlobal* const global = skd_slice_load(module->globals, id);
			const SKDIRBind kind = (SKDIRBind)global->binding.kind;
			const SKDUint32 number = global->binding.number;
			const SKDType* const type = global->symbol.type;
			if (!skd_ir_bind_allowed(kind, SKD_IR_BUILTIN_POSITION, stage, false)
			 || !skd_ir_bind_occupy(verify->ctx, &verify->slots, kind, number, type, id, &other))
			{
				verify->owner = skd_slice_load(module->functions, entry)->symbol.name;
				skd_ir_verify_report(verify, "its bindings", "don't fit its stage or share a slot");
			}
		}
	}
}

static void skd_ir_verify_calls(SKDIRVerify* verify) {
	SKDContext* const ctx = verify->ctx;
	const SKDIRFunctions functions = verify->module->functions;
	const SKDLength n_functions = skd_slice_length(functions);
	const SKDLength n_visits = n_functions + skd_slice_length(verify->module->globals);
	SKDArena* const scratch = skd_acquire_scratch(ctx);
	const SKDAllocator* const allocator = &scratch->allocator;
	SKDUint8* const visits = SKD_ALLOC_ARRAY(ctx, allocator, SKDUint8, n_visits, true);
	SKDLength* const next = SKD_ALLOC_ARRAY(ctx, allocator, SKDLength, n_functions, true);
	SKDUint32* const stack = SKD_ALLOC_ARRAY(ctx, allocator, SKDUint32, n_functions, false);
	skd_ir_verify_acyclic(verify, visits, next, stack);
	for (SKDUint32 i = 0; i < n_functions; i++) {
		if (skd_slice_load(functions, i)->stage != SKD_IR_STAGE_NONE) {
			skd_ir_verify_reach(verify, i, visits, stack);
		}
	}
	skd_release_scratch(ctx, scratch);
}

#define SKD_IR_VERIFY_SCRATCH(o, V, H, M, S) \
	M(o, types, 64) S(o, nominals, 16) S(o, imports, 8) S(o, scoped, 16) H(o, slots) \
	V(o, bindings, SKDArg, 8) V(o, scope, SKDIRValue, 64) V(o, calls, SKDUint32, 64) \
	V(o, starts, SKDLength, count + 1)

static void skd_ir_verify_acquire(SKDIRVerify* verify) {
	SKDContext* const ctx = verify->ctx;
	const SKDLength count = skd_slice_length(verify->module->functions);
	skd_acquire_scratch_members(SKD_IR_VERIFY_SCRATCH, verify)
	skd_vec_resize(ctx, verify->starts, count + 1);
}

static void skd_ir_verify_release(SKDIRVerify* verify) {
	SKDContext* const ctx = verify->ctx;
	skd_release_scratch_members(SKD_IR_VERIFY_SCRATCH, verify)
}

#undef SKD_IR_VERIFY_SCRATCH

static SKDBool skd_ir_verify_callee(SKDIRVerify* verify, const SKDIRFunction* fn,
                                    SKDIRCallee callee)
{
	const SKDIRFunctions templates = verify->module->templates;
	const SKDLength n_templates = skd_slice_length(templates);
	const SKDArgs generics = skd_type_generics(fn->symbol.type);
	const SKDType* const type = callee.type;
	if (callee.template_id == SKD_IR_TEMPLATE_NONE && type && type->kind == SKD_TYPE_KIND_PARAM) {
		const SKDUint32 index = type->as.param.index;
		if (index < skd_slice_length(generics) && skd_slice_addr(generics, index)->type == type
		 && skd_type_is_function(type))
		{
			return true;
		}
	}
	if (callee.template_id >= n_templates || !skd_ir_verify_type(verify, type, true)) {
		return false;
	}
	const SKDType* const pattern = skd_slice_load(templates, callee.template_id)->symbol.type;
	return skd_ir_verify_binds(verify, pattern, type);
}

static void skd_ir_verify_templates(SKDIRVerify* verify) {
	const SKDIRFunctions templates = verify->module->templates;
	verify->generic = true;
	for skd_slice_each(SKDIRFunction* const, elem, templates) {
		skd_ir_verify_signature(verify, *elem);
	}
	for skd_slice_each(SKDIRFunction* const, elem, templates) {
		const SKDIRFunction* const fn = *elem;
		verify->owner = fn->symbol.name;
		for skd_slice_each(const SKDIRCallee, callee, fn->callees) {
			if (!skd_ir_verify_callee(verify, fn, *callee)) {
				skd_ir_verify_report(verify, "its calls of templates",
					"include one that doesn't fit its template");
			}
		}
		skd_ir_verify_function(verify, fn);
	}
	skd_vec_clear(verify->calls);
	verify->generic = false;
}

static SKDBool skd_ir_verify_bound(const SKDIRGlobal* global) {
	const SKDIRBinding binding = global->binding;
	const SKDIRBind kind = (SKDIRBind)binding.kind;
	const SKDType* const type = global->symbol.type;
	if (skd_slice_length(global->data) != 0 || binding.interpolate != 0 || binding.index != 0) {
		return false;
	} else if (skd_ir_bind_is_handle(kind)) {
		return skd_ir_bind_takes(kind, type);
	} else if (kind == SKD_IR_BIND_HEAP) {
		return skd_type_heap(type) != 0 && type->leaves < 0xffffffffu;
	}
	const SKDType* const leaf = skd_type_unarray(type);
	return skd_ir_bind_is_buffer(kind) && !skd_type_is_handle(type)
	    && type->kind != SKD_TYPE_KIND_REFERENCE
	    && (kind == SKD_IR_BIND_STORAGE || !skd_type_unsized(type))
	    && (leaf->kind != SKD_TYPE_KIND_STRUCT || skd_type_layout(leaf) != SKD_LAYOUT_NONE);
}

static SKDBool skd_ir_verify_data(const SKDIRGlobal* global) {
	const SKDType* const type = global->symbol.type;
	const SKDLength n_values = skd_slice_length(global->data);
	if (global->storage == SKD_IR_STORAGE_WORKGROUP) {
		return n_values == 0;
	}
	return global->storage == SKD_IR_STORAGE_CONSTANT && skd_const_bounded(type)
	    && (n_values == 0 || n_values == skd_const_count(type));
}

static void skd_ir_verify_module(SKDIRVerify* verify) {
	const SKDIRModule* const module = verify->module;
	SKDLength* start = verify->starts;
	skd_ir_verify_header(verify);
	skd_ir_verify_templates(verify);
	for skd_slice_each(SKDIRGlobal* const, elem, module->globals) {
		const SKDIRGlobal* const global = *elem;
		const SKDType* const type = global->symbol.type;
		verify->owner = global->symbol.name;
		if (!skd_ir_verify_type(verify, type, true) || skd_type_is_generic(type)) {
			skd_ir_verify_report(verify, "its type", "is damaged");
		} else if (global->symbol.linkage > SKD_IR_LINKAGE_IMPORT) {
			skd_ir_verify_report(verify, "its linkage", "is none that exists");
		} else if (!skd_ir_verify_file(verify, global->symbol.file)) {
			skd_ir_verify_report(verify, "its file", "is none in the file table");
		}
		const SKDBool bound = global->storage == SKD_IR_STORAGE_BOUND;
		if (bound && !skd_ir_verify_bound(global)) {
			skd_ir_verify_report(verify, "its binding", "doesn't fit its type");
		} else if (!bound && !skd_ir_verify_data(global)) {
			skd_ir_verify_report(verify, "its data", "doesn't fit its type and storage");
		}
	}
	// All signatures are checked before any body. Calls are checked against the type of the callee.
	for skd_slice_each(SKDIRFunction* const, elem, module->functions) {
		skd_ir_verify_signature(verify, *elem);
	}
	for skd_slice_each(SKDIRFunction* const, elem, module->functions) {
		verify->has_const_ops = false;
		skd_ir_verify_function(verify, *elem);
		if (verify->has_const_ops && !skd_ir_find_unset(module, *elem)) {
			skd_ir_verify_report(verify, "its compile-time instructions",
				"remain though every constant it reads has a value");
		}
		*++start = skd_vec_length(verify->calls);
	}
	skd_ir_verify_calls(verify);
}

static void skd_ir_verify_execute(void* udata) {
	SKDIRVerify* const verify = (SKDIRVerify*)udata;
	skd_ir_verify_acquire(verify);
	skd_ir_verify_module(verify);
	skd_ir_verify_release(verify);
}

SKDStatus skd_ir_verify(SKDIRModule* module, SKDContext* ctx) {
	SKDIRVerify verify;
	skd_profile_begin(ctx, SKD_STRING("verify"));
	skd_memory_fill(&verify, 0, sizeof verify);
	verify.module = module;
	verify.ctx = ctx;
	return skd_profile_end(ctx, skd_context_execute(ctx, skd_ir_verify_execute, &verify));
}
