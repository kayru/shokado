#include "skd_gen.h"
#include "skd_context.h"
#include "skd_const.h"
#include "skd_type.h"

// Lowering of memory holding structs or arrays of arrays into one array per leaf. DXIL allows only
// one-dimensional arrays of scalars and vectors in locals, constants, and workgroup memory. Each
// leaf of the type, a scalar, vector, or other value that isn't an array, a table, a matrix, or a
// struct, gets an array with an element for every place it occurs in the object, in the order of
// the type. Arrays, tables, and matrices multiply the index of a reference by their length and add
// the index of the access. Fields pick the leaves of the field. Loads and stores of anything but a
// leaf are split into one for each element of each leaf. In workgroup memory vectors are arrays of
// their lanes too, since DXIL has no pointers into the lanes of a vector there and a load and a
// store of the whole vector would race with other threads writing the other lanes.
//
//   let a: [array; 4]S where S is { x: f32, y: [array; 2]u32 }
//                     -> x: [array; 4]f32, y: [array; 8]u32
//   load a[i].y[j]    -> load y[i * 2 + j]
//   load a[i]         -> construct S { load x[i], construct { load y[i * 2], load y[i * 2 + 1] } }

typedef struct SKDLowerSplit       SKDLowerSplit;
typedef struct SKDLowerSplitRef    SKDLowerSplitRef;
typedef struct SKDLowerSplitObject SKDLowerSplitObject;

struct SKDLowerSplitRef {
	const SKDType* node;  // type referenced, null for a value outside split memory
	SKDUint32      object;
	SKDUint32      leaf;  // first leaf of the node among those of the object
	SKDIROperand   index; // of the node among the places it occurs in the object
};

struct SKDLowerSplitObject {
	SKDLength first; // of the references to the leaves, in SKDLowerSplit::roots
	SKDSpace  space;
	SKDBool   lanes;
};

struct SKDLowerSplit {
	SKDLower                    lower;
	SKDArena*                   arena;
	SKDLowerSplitRef*           refs;    // one per value of the function
	SKDLength                   n_refs;
	SKDVec(SKDLowerSplitObject) objects; // of the function
	SKDVec(SKDIROperand)        roots;
	SKDUint32*                  split;   // first leaf global of each global plus one
	SKDVec(SKDIRGlobal)         globals; // leaves of split globals
	SKDBitset                   escaped; // globals left whole
	SKDBitset                   locals;  // allocas of the function left whole
};

static SKDBool skd_lower_split_lanes(SKDSpace space) {
	return space == SKD_SPACE_WORKGROUP;
}

static SKDBool skd_lower_split_array_like(const SKDType* type, SKDBool lanes) {
	return type->kind == SKD_TYPE_KIND_ARRAY || type->kind == SKD_TYPE_KIND_TABLE
	    || type->kind == SKD_TYPE_KIND_MATRIX || (lanes && type->kind == SKD_TYPE_KIND_VECTOR);
}

static SKDBool skd_lower_split_is_leaf(const SKDType* type, SKDBool lanes) {
	return type->kind != SKD_TYPE_KIND_STRUCT && !skd_lower_split_array_like(type, lanes);
}

static SKDBool skd_lower_split_needed(const SKDType* type, SKDBool lanes) {
	return type->kind == SKD_TYPE_KIND_STRUCT || (lanes && type->kind == SKD_TYPE_KIND_VECTOR)
	    || (skd_lower_split_array_like(type, lanes)
	     && !skd_lower_split_is_leaf(skd_type_member(type, 0), lanes));
}

static SKDLength skd_lower_split_count(const SKDType* type, SKDBool lanes) {
	if (skd_lower_split_is_leaf(type, lanes)) {
		return 1;
	} else if (type->kind != SKD_TYPE_KIND_STRUCT) {
		return skd_lower_split_count(skd_type_member(type, 0), lanes);
	}
	SKDLength count = 0;
	for (SKDLength n = skd_type_length(type), i = 0; i < n; i++) {
		count += skd_lower_split_count(skd_type_member(type, i), lanes);
	}
	return count;
}

// Element type and number of places of each leaf, in order.
static void skd_lower_split_leaves(SKDContext* ctx, const SKDType* type, SKDBool lanes,
                                   SKDUint64 places, SKDVec(const SKDType*)* types,
                                   SKDVec(SKDUint64)* counts)
{
	if (skd_lower_split_is_leaf(type, lanes)) {
		skd_vec_push(ctx, *types, type);
		skd_vec_push(ctx, *counts, places);
	} else if (type->kind != SKD_TYPE_KIND_STRUCT) {
		const SKDUint64 length = skd_type_length(type);
		skd_lower_split_leaves(ctx, skd_type_member(type, 0), lanes, places * length, types, counts);
	} else {
		for (SKDLength n = skd_type_length(type), i = 0; i < n; i++) {
			skd_lower_split_leaves(ctx, skd_type_member(type, i), lanes, places, types, counts);
		}
	}
}

// Moves the words of each place of each leaf from data, in the order of the type, to the end of
// the words of the leaf.
static void skd_lower_split_data(const SKDType* type, const SKDUint64** data, SKDUint64** out) {
	if (skd_lower_split_is_leaf(type, false)) {
		const SKDLength words = skd_const_count(type);
		skd_memory_copy(*out, *data, sizeof(SKDUint64) * words);
		*out += words;
		*data += words;
	} else if (type->kind != SKD_TYPE_KIND_STRUCT) {
		const SKDType* const elem = skd_type_member(type, 0);
		for (SKDLength n = skd_type_length(type), i = 0; i < n; i++) {
			skd_lower_split_data(elem, data, out);
		}
	} else {
		for (SKDLength n = skd_type_length(type), i = 0; i < n; i++) {
			const SKDType* const field = skd_type_member(type, i);
			skd_lower_split_data(field, data, out);
			out += skd_lower_split_count(field, false);
		}
	}
}

static const SKDType* skd_lower_split_array(SKDIRPass* pass, const SKDType* elem, SKDUint64 length)
{
	const SKDType* array_type = SKD_NULLPTR;
	SKDArg extent = skd_arg_value(&SKD_TYPE_U32, &length, 1);
	SKDType array = skd_type_compose(SKD_TYPE_KIND_ARRAY, &elem, 1);
	array.args = skd_agg(SKDArgs){ &extent, 1 };
	skd_type_intern(&pass->module->types, pass->ctx, array, &array_type);
	return array_type;
}

static SKDIROperand skd_lower_split_root(SKDLowerSplit* split, SKDUint32 object, SKDUint32 leaf) {
	return split->roots[split->objects[object].first + leaf];
}

// index * length + at, folded when both are literals.
static SKDIROperand skd_lower_split_step(SKDLowerSplit* split, SKDIROperand index, SKDUint64 length,
                                         SKDIROperand at)
{
	SKDLower* const lower = &split->lower;
	const SKDType* const u32 = &SKD_TYPE_U32;
	if (index.literal && at.literal) {
		return skd_ir_literal((SKDUint32)(index.word * length + at.word));
	}
	SKDIROperand scaled = index;
	if (index.literal && index.word == 0) {
		return at;
	} else if (length != 1) {
		scaled = skd_lower_apply(lower, SKD_IR_IMUL, u32, index, skd_ir_literal((SKDUint32)length));
	}
	return at.literal && at.word == 0 ? scaled : skd_lower_apply(lower, SKD_IR_IADD, u32, scaled, at);
}

static SKDIROperand skd_lower_split_index(SKDLowerSplit* split, const SKDIRInst* inst,
                                          const SKDType* node)
{
	const SKDIROperand at = skd_ir_operand(inst, 1);
	if (at.literal) {
		const SKDUint64 last = skd_type_length(node) - 1;
		return skd_ir_literal((SKDUint32)SKD_MIN(at.word, last));
	}
	const SKDType* const type = skd_ir_edit_type(&split->lower.pass.editor, at.word);
	const SKDBool word = type->kind == SKD_TYPE_KIND_SCALAR
	                  && skd_type_scalar_equal(type->as.scalar, SKD_TYPE_U32.as.scalar);
	return word ? at : skd_lower_cast(&split->lower, SKD_IR_CONVERT, &SKD_TYPE_U32, at, type);
}

static SKDIROperand skd_lower_split_leaf(SKDLowerSplit* split, const SKDLowerSplitRef* ref) {
	const SKDSpace space = split->objects[ref->object].space;
	const SKDType* const pointer = skd_lower_intern_reference(&split->lower.pass, ref->node, space);
	const SKDIROperand root = skd_lower_split_root(split, ref->object, ref->leaf);
	return skd_lower_apply(&split->lower, SKD_IR_ACCESS, pointer, root, ref->index);
}

static SKDLowerSplitRef skd_lower_split_member(SKDLowerSplit* split, const SKDLowerSplitRef* ref,
                                               SKDIROperand at)
{
	SKDLowerSplitRef member = *ref;
	const SKDType* const node = ref->node;
	const SKDBool lanes = split->objects[ref->object].lanes;
	if (node->kind == SKD_TYPE_KIND_STRUCT) {
		for (SKDUint32 i = 0; i < at.word; i++) {
			member.leaf += (SKDUint32)skd_lower_split_count(skd_type_member(node, i), lanes);
		}
		member.node = skd_type_member(node, at.word);
		return member;
	}
	member.node = skd_type_member(node, 0);
	member.index = skd_lower_split_step(split, ref->index, skd_type_length(node), at);
	return member;
}

static SKDIROperand skd_lower_split_load(SKDLowerSplit* split, const SKDLowerSplitRef* ref) {
	SKDLower* const lower = &split->lower;
	if (skd_lower_split_is_leaf(ref->node, split->objects[ref->object].lanes)) {
		const SKDIROperand pointer = skd_lower_split_leaf(split, ref);
		return skd_lower_apply(lower, SKD_IR_LOAD, ref->node, pointer, SKD_IR_NONE);
	}
	const SKDLength n = skd_type_length(ref->node);
	SKDIROperand* const members = SKD_ALLOC_ARRAY(lower->pass.ctx, &split->arena->allocator,
		SKDIROperand, n, false);
	for (SKDLength i = 0; i < n; i++) {
		const SKDIROperand at = skd_ir_literal((SKDUint32)i);
		const SKDLowerSplitRef member = skd_lower_split_member(split, ref, at);
		members[i] = skd_lower_split_load(split, &member);
	}

	if (n <= SKD_IR_LIMIT) {
		return skd_lower_emit(lower, SKD_IR_CONSTRUCT, ref->node, members, (SKDUint32)n);
	}

	SKDIROperand value = skd_lower_emit(lower, SKD_IR_UNDEF, ref->node, SKD_NULLPTR, 0);
	for (SKDLength i = 0; i < n; i++) {
		const SKDIROperand parts[3] = { value, members[i], skd_ir_literal((SKDUint32)i) };
		value = skd_lower_emit(lower, SKD_IR_INSERT, ref->node, parts, 3);
	}
	return value;
}

static void skd_lower_split_store(SKDLowerSplit* split, const SKDLowerSplitRef* ref,
                                  SKDIROperand value)
{
	SKDLower* const lower = &split->lower;
	if (skd_lower_split_is_leaf(ref->node, split->objects[ref->object].lanes)) {
		const SKDIROperand pointer = skd_lower_split_leaf(split, ref);
		const SKDIROperand operands[2] = { pointer, value };
		skd_ir_edit_build(&lower->pass.editor, lower->at.block, lower->at.index, SKD_IR_STORE,
			SKD_NULLPTR, 0, operands, 2, SKD_NULLPTR);
		return;
	}
	for (SKDLength n = skd_type_length(ref->node), i = 0; i < n; i++) {
		const SKDIROperand at = skd_ir_literal((SKDUint32)i);
		const SKDLowerSplitRef member = skd_lower_split_member(split, ref, at);
		const SKDIROperand part = skd_lower_extract(lower, member.node, value, (SKDUint32)i);
		skd_lower_split_store(split, &member, part);
	}
}

// Leaf globals of global id, made once for the module from the array types of its leaves.
static SKDUint32 skd_lower_split_global(SKDLowerSplit* split, SKDUint32 id, const SKDType* type,
                                        const SKDType* const* arrays, SKDLength n_leaves)
{
	SKDIRPass* const pass = &split->lower.pass;
	SKDContext* const ctx = pass->ctx;
	if (split->split[id]) {
		return split->split[id] - 1;
	}
	const SKDIRGlobal* const global = skd_slice_load(pass->module->globals, id);
	const SKDLength n_globals = skd_slice_length(pass->module->globals);
	const SKDUint32 first = (SKDUint32)(n_globals + skd_vec_length(split->globals));
	const SKDBool constant = skd_slice_length(global->data) != 0;
	SKDUint64** const cursors = SKD_ALLOC_ARRAY(ctx, &split->arena->allocator, SKDUint64*, n_leaves,
		false);
	for (SKDLength i = 0; i < n_leaves; i++) {
		const SKDLength words = skd_const_count(arrays[i]);
		SKDIRGlobal leaf;
		skd_memory_fill(&leaf, 0, sizeof leaf);
		leaf.symbol.name = global->symbol.name;
		leaf.symbol.type = arrays[i];
		leaf.storage = global->storage;
		if (constant) {
			SKDUint64* const data = SKD_ALLOC_ARRAY(ctx, &split->arena->allocator, SKDUint64, words,
				false);
			leaf.data = skd_agg(SKDIRImms){ data, words };
			cursors[i] = data;
		}
		skd_vec_push(ctx, split->globals, leaf);
	}
	if (constant) {
		const SKDUint64* data = skd_slice_data(global->data);
		skd_lower_split_data(type, &data, cursors);
	}
	split->split[id] = first + 1;
	return first;
}

// Constants without data are set when the module is instantiated and stay whole. Objects also stay
// whole when a reference into them above a leaf reaches anything but an access, a
// load, or a store, such as a call. Globals are judged across the module so workgroup memory is
// never split in one function and whole in another.
typedef struct SKDLowerSplitScan SKDLowerSplitScan;

struct SKDLowerSplitScan {
	const SKDIRModule*   module;
	const SKDIRFunction* function;
	SKDSint64*           roots;   // object of each value, a local as value + 1 or a global as -(id + 1)
	SKDBitset*           locals;  // allocas that escape, null when only globals are scanned
	SKDBitset*           globals; // globals that escape
};

static SKDBool skd_lower_split_candidate(const SKDIRModule* module, const SKDIRFunction* fn,
                                         const SKDIRInst* inst)
{
	const SKDIROpcode opcode = skd_ir_opcode(inst);
	if (opcode != SKD_IR_ALLOCA && opcode != SKD_IR_GLOBAL) {
		return false;
	} else if (opcode == SKD_IR_GLOBAL) {
		const SKDIRGlobal* const global = skd_slice_load(module->globals, skd_ir_index(inst, 0));
		const SKDBool unset = global->storage == SKD_IR_STORAGE_CONSTANT
		                   && skd_slice_length(global->data) == 0;
		if (global->storage == SKD_IR_STORAGE_BOUND || unset) {
			return false;
		}
	}
	const SKDType* const pointer = skd_ir_value_type(fn, skd_ir_result(inst));
	const SKDBool lanes = skd_lower_split_lanes(skd_type_space_of(pointer)->as.space);
	return skd_lower_split_needed(skd_type_nonref(pointer), lanes);
}

static SKDBool skd_lower_split_scan_inst(void* udata, SKDIRInst* inst) {
	SKDLowerSplitScan* const scan = (SKDLowerSplitScan*)udata;
	const SKDIROpcode opcode = skd_ir_opcode(inst);
	if (skd_lower_split_candidate(scan->module, scan->function, inst)) {
		const SKDIRValue result = skd_ir_result(inst);
		scan->roots[result] = opcode == SKD_IR_GLOBAL
			? -(SKDSint64)skd_ir_index(inst, 0) - 1
			: (SKDSint64)result + 1;
		return true;
	}
	for (SKDLength n = skd_slice_length(skd_ir_operands(inst)), i = 0; i < n; i++) {
		const SKDBool value = !skd_ir_is_literal_at(inst, i) && !skd_ir_is_fixed(opcode, i);
		const SKDSint64 root = value ? scan->roots[skd_ir_index(inst, i)] : 0;
		if (root == 0) {
			continue;
		} else if (i == 0 && opcode == SKD_IR_ACCESS) {
			const SKDType* const pointer = skd_ir_value_type(scan->function, skd_ir_result(inst));
			const SKDBool lanes = skd_lower_split_lanes(skd_type_space_of(pointer)->as.space);
			scan->roots[skd_ir_result(inst)] = skd_lower_split_is_leaf(skd_type_nonref(pointer), lanes)
				? 0
				: root;
		} else if (i == 0 && (opcode == SKD_IR_LOAD || opcode == SKD_IR_STORE)) {
			continue;
		} else if (root < 0) {
			skd_bitset_mark(scan->globals, (SKDLength)(-root - 1));
		} else if (scan->locals) {
			skd_bitset_mark(scan->locals, (SKDLength)(root - 1));
		}
	}
	return true;
}

static void skd_lower_split_scan(SKDLowerSplit* split, const SKDIRFunction* fn, SKDBitset* locals) {
	SKDContext* const ctx = split->lower.pass.ctx;
	SKDArena* const arena = skd_acquire_scratch(ctx);
	const SKDLength n_values = skd_slice_length(fn->values);
	SKDLowerSplitScan scan = {
		split->lower.pass.module, fn, SKD_NULLPTR, locals, &split->escaped
	};
	scan.roots = SKD_ALLOC_ARRAY(ctx, &arena->allocator, SKDSint64, n_values, true);
	skd_ir_visit(fn, skd_ir_body(fn), skd_lower_split_scan_inst, &scan);
	skd_release_scratch(ctx, arena);
}

// Leaf arrays of a split object start where the object was made and replace it.
static void skd_lower_split_object(SKDLowerSplit* split, const SKDIRInst* inst) {
	SKDLower* const lower = &split->lower;
	SKDIRPass* const pass = &lower->pass;
	SKDContext* const ctx = pass->ctx;
	const SKDType* const pointer = skd_ir_value_type(pass->function, skd_ir_result(inst));
	const SKDType* const type = skd_type_nonref(pointer);
	const SKDSpace space = skd_type_space_of(pointer)->as.space;
	const SKDBool lanes = skd_lower_split_lanes(space);
	const SKDLowerSplitObject object = { skd_vec_length(split->roots), space, lanes };
	const SKDBool global = skd_ir_opcode(inst) == SKD_IR_GLOBAL;
	SKDVec(const SKDType*) types = skd_acquire_scratch_vec(ctx, const SKDType*, 8);
	SKDVec(SKDUint64) counts = skd_acquire_scratch_vec(ctx, SKDUint64, 8);
	skd_lower_split_leaves(ctx, type, lanes, 1, &types, &counts);
	const SKDLength n_leaves = skd_vec_length(types);
	for (SKDLength i = 0; i < n_leaves; i++) {
		types[i] = skd_lower_split_array(pass, types[i], counts[i]);
	}

	const SKDUint32 first = global
		? skd_lower_split_global(split, skd_ir_index(inst, 0), type, types, n_leaves)
		: 0;
	for (SKDLength i = 0; i < n_leaves; i++) {
		const SKDType* const leaf = skd_lower_intern_reference(pass, types[i], space);
		const SKDIROperand root = global
			? skd_lower_apply(lower, SKD_IR_GLOBAL, leaf, skd_ir_literal(first + (SKDUint32)i),
				SKD_IR_NONE)
			: skd_lower_emit(lower, SKD_IR_ALLOCA, leaf, SKD_NULLPTR, 0);
		skd_vec_push(ctx, split->roots, root);
	}
	skd_release_scratch_vec(ctx, counts);
	skd_release_scratch_vec(ctx, types);
	const SKDLowerSplitRef ref = {
		type, (SKDUint32)skd_vec_length(split->objects), 0, skd_ir_literal(0)
	};
	skd_vec_push(ctx, split->objects, object);
	split->refs[skd_ir_result(inst)] = ref;
}

static const SKDLowerSplitRef* skd_lower_split_ref(const SKDLowerSplit* split,
                                                   const SKDIRInst* inst, SKDLength index)
{
	if (skd_ir_is_literal_at(inst, index)) {
		return SKD_NULLPTR;
	}
	const SKDIRValue value = skd_ir_index(inst, index);
	return value < split->n_refs && split->refs[value].node ? &split->refs[value] : SKD_NULLPTR;
}

static SKDBool skd_lower_split_root_of(const SKDLowerSplit* split, const SKDIRInst* inst) {
	const SKDIRPass* const pass = &split->lower.pass;
	if (!skd_lower_split_candidate(pass->module, pass->function, inst)) {
		return false;
	} else if (skd_ir_opcode(inst) == SKD_IR_GLOBAL) {
		return !skd_bitset_test(&split->escaped, skd_ir_index(inst, 0));
	}
	return !skd_bitset_test(&split->locals, skd_ir_result(inst));
}

static void skd_lower_split_visit(SKDIRPass* pass, SKDIRBlock* block, SKDLength at) {
	SKDLowerSplit* const split = (SKDLowerSplit*)pass;
	SKDLower* const lower = &split->lower;
	SKDIRSlot* const slot = skd_slice_addr(block->insts, at);
	SKDIRInst* const inst = slot->inst;
	const SKDIROpcode opcode = skd_ir_opcode(inst);
	lower->at = skd_agg(SKDLowerPlace){ block, at };
	lower->slot = slot;
	if (skd_lower_split_root_of(split, inst)) {
		skd_lower_split_object(split, inst);
		skd_ir_pass_remove(pass, inst, SKD_IR_NONE);
		return;
	}
	if (opcode != SKD_IR_LOAD && opcode != SKD_IR_STORE && opcode != SKD_IR_ACCESS) {
		return;
	}

	const SKDLowerSplitRef* const ref = skd_lower_split_ref(split, inst, 0);
	if (!ref) {
		return;
	} else if (opcode == SKD_IR_LOAD) {
		skd_ir_pass_remove(pass, inst, skd_lower_split_load(split, ref));
	} else if (opcode == SKD_IR_STORE) {
		skd_lower_split_store(split, ref, skd_ir_operand(inst, 1));
		skd_ir_pass_remove(pass, inst, SKD_IR_NONE);
	} else {
		const SKDIROperand index = ref->node->kind == SKD_TYPE_KIND_STRUCT
			? skd_ir_operand(inst, 1)
			: skd_lower_split_index(split, inst, ref->node);
		const SKDLowerSplitRef member = skd_lower_split_member(split, ref, index);
		if (!skd_lower_split_is_leaf(member.node, split->objects[member.object].lanes)) {
			split->refs[skd_ir_result(inst)] = member;
			skd_ir_pass_remove(pass, inst, SKD_IR_NONE);
			return;
		}
		const SKDIROperand operands[2] = {
			skd_lower_split_root(split, member.object, member.leaf), member.index
		};
		skd_lower_rebuild(pass, slot, SKD_IR_ACCESS, operands, 2);
	}
}

static void skd_lower_split_function(SKDIRPass* pass) {
	SKDLowerSplit* const split = (SKDLowerSplit*)pass;
	split->n_refs = pass->values;
	split->refs = SKD_ALLOC_ARRAY(pass->ctx, &split->arena->allocator, SKDLowerSplitRef,
		split->n_refs, true);
	skd_bitset_init(pass->ctx, &split->locals, &split->arena->allocator, split->n_refs);
	skd_lower_split_scan(split, pass->function, &split->locals);
	skd_vec_clear(split->objects);
	skd_vec_clear(split->roots);
	skd_ir_pass_each(pass, skd_lower_split_visit);
}

void skd_lower_split(SKDIRModule* module, SKDLowerFlags flags, SKDContext* ctx) {
	SKDLowerSplit split;
	skd_memory_fill(&split, 0, sizeof split);
	split.lower.flags = flags;
	split.arena = skd_acquire_scratch(ctx);
	const SKDLength n_globals = skd_slice_length(module->globals);
	split.split = SKD_ALLOC_ARRAY(ctx, &split.arena->allocator, SKDUint32, n_globals, true);
	skd_bitset_init(ctx, &split.escaped, &split.arena->allocator, n_globals);
	split.lower.pass.module = module;
	split.lower.pass.ctx = ctx;
	for skd_slice_each(SKDIRFunction* const, fn, module->functions) {
		if (skd_ir_body(*fn)) {
			skd_lower_split_scan(&split, *fn, SKD_NULLPTR);
		}
	}
	split.objects = skd_acquire_scratch_vec(ctx, SKDLowerSplitObject, 4);
	split.roots = skd_acquire_scratch_vec(ctx, SKDIROperand, 16);
	split.globals = skd_acquire_scratch_vec(ctx, SKDIRGlobal, 4);
	skd_lower_run(&split.lower.pass, module, ctx, skd_lower_split_function);
	skd_ir_add_globals(module, ctx, split.globals, skd_vec_length(split.globals));
	skd_release_scratch_vec(ctx, split.globals);
	skd_release_scratch_vec(ctx, split.roots);
	skd_release_scratch_vec(ctx, split.objects);
	skd_release_scratch(ctx, split.arena);
}
