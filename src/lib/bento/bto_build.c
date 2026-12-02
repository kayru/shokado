#include "bto_build.h"
#include "bto_config.h"
#include "skd_context.h"
#include "skd_system.h"
#include "skd_table.h"
#include "skd_type.h"
#include "skd_const.h"
#include "bto_parse.h"
#include "skd_ir.h"
#include "skd_stream.h"
#include "skd_fmt.h"

typedef struct BTOBuild         BTOBuild;
typedef struct BTOBuildVariable BTOBuildVariable;
typedef struct BTOBuildLoop     BTOBuildLoop;
typedef struct BTOBuildRun      BTOBuildRun;
typedef struct BTOBuildFill     BTOBuildFill;

enum BTOBuildLocal {
	BTO_BUILD_LOCAL_VALUE,
	BTO_BUILD_LOCAL_SLOT,
	BTO_BUILD_LOCAL_REFERENCE,
	BTO_BUILD_LOCAL_MEMORY,
	BTO_BUILD_LOCAL_INPUTS
};
typedef enum BTOBuildLocal BTOBuildLocal;

struct BTOBuildVariable {
	SKDIROperand  value;
	BTOBuildLocal kind;
};

struct BTOBuildLoop {
	BTOASTNode*       step;
	SKDBool           breaks;
	const BTOASTNode* for_in;
	SKDIROperand      cursor;
};

struct BTOBuildRun {
	SKDUint64 low;
	SKDUint64 high;
	SKDUint64 position;
};

struct BTOBuildFill {
	const SKDType* type;
	SKDIROperand   value;
	SKDLength      position;
};

typedef SKDSet(const BTOASTNode*) BTOBuildNodes;
typedef SKDMap(const SKDType*, const BTOASTNode*) BTOBuildScope;
typedef SKDIROperand (*BTOBuildRule)(BTOBuild* build, BTOASTNode* node);

struct BTOBuild {
	SKDContext*                                 ctx;
	SKDStatus                                   status;          // set by an error while building
	BTOAST*                                     ast;
	SKDIRBuilder                                builder;
	SKDMap(const BTOASTNode*, BTOBuildVariable) variables;       // backed by a scratch arena of the context
	BTOBuildNodes                               functions;       // in the order declared, backed by a scratch arena of the context
	BTOBuildNodes                               templates;       // in the order declared, backed by a scratch arena of the context
	BTOBuildNodes                               indexed;
	SKDMap(const BTOASTNode*, SKDIROperand)     keys;            // backed by a scratch arena of the context
	SKDBool                                     memoizing;
	SKDVec(BTOBuildLoop)                        loops;           // backed by a scratch arena of the context
	SKDVec(SKDBool)                             branches;        // backed by a scratch arena of the context
	SKDVec(SKDIROperand)                        values;          // backed by a scratch arena of the context
	SKDVec(SKDIROperand)                        inputs;          // backed by a scratch arena of the context
	SKDVec(BTOBuildScope)                       scopes;          // contexts given in each open block, backed by a scratch arena of the context
	SKDTable                                    globals_by_node; // backed by a scratch arena of the context
	SKDTable                                    bound;           // bound globals by name, type, and binding, backed by a scratch arena of the context
	SKDLength                                   first;           // the generic of the function's first value argument
	SKDBool                                     unreachable;
};

static SKDIROperand bto_build_expression(BTOBuild* build, BTOASTNode* node);
static void bto_build_statement(BTOBuild* build, BTOASTNode* node);
static void bto_build_item(BTOBuild* build, BTOASTNode* item);

static SKDIROperand bto_build_mark_failure(BTOBuild* build) {
	build->status = SKD_STATUS_SEMA;
	return SKD_IR_NONE;
}

#define bto_build_fail(build, at, ...) \
	(skd_report((build)->ctx, bto_ast_diagnostic((build)->ast, SKD_STATUS_SEMA, (at)), __VA_ARGS__), \
		bto_build_mark_failure(build))

static const SKDType* bto_build_intern_reference(BTOBuild* build, const SKDType* target,
                                                 SKDSpace space)
{
	const SKDType* type = SKD_NULLPTR;
	skd_type_intern_reference(&build->builder.module->types, build->ctx, target, space, &type);
	return type;
}

static void bto_build_push(BTOBuild* build, SKDIROperand value) {
	skd_vec_push(build->ctx, build->values, value);
}

static SKDIROperand bto_build_value(BTOBuild* build, SKDIROpcode opcode, const SKDType* type,
                                    const SKDIROperand* operands, SKDLength count)
{
	return skd_ir_build_value(&build->builder, opcode, type, operands, (SKDUint32)count);
}

static SKDIROperand bto_build_index(BTOBuild* build, SKDUint64 index) {
	return skd_ir_build_i32(&build->builder, (SKDSint32)index);
}

static SKDIROperand bto_build_binary(BTOBuild* build, SKDIROpcode opcode, const SKDType* type,
                                     SKDIROperand lhs, SKDIROperand rhs)
{
	const SKDIROperand operands[2] = { lhs, rhs };
	return bto_build_value(build, opcode, type, operands, 2);
}

static SKDIROperand bto_build_extract(BTOBuild* build, const SKDType* type, SKDIROperand base,
                                      SKDLength index)
{
	const SKDIROperand operands[2] = { base, bto_build_index(build, index) };
	return bto_build_value(build, SKD_IR_EXTRACT, type, operands, 2);
}

static SKDIROperand bto_build_insert(BTOBuild* build, const SKDType* type, SKDIROperand base,
                                     SKDIROperand part, SKDLength index)
{
	const SKDIROperand operands[3] = { base, part, bto_build_index(build, index) };
	return bto_build_value(build, SKD_IR_INSERT, type, operands, 3);
}

static SKDIROperand bto_build_element(BTOBuild* build, const SKDType* whole, const SKDType* type,
                                      SKDIROperand value, SKDLength index)
{
	SKDUint32 input = 0;
	if (whole->kind == SKD_TYPE_KIND_TUPLE) {
		return skd_ir_value(value.word + (SKDIRValue)index);
	} else if (whole->kind == SKD_TYPE_KIND_REFERENCE) {
		return bto_build_binary(build, SKD_IR_ACCESS, type, value, bto_build_index(build, index));
	} else if (whole->kind == SKD_TYPE_KIND_STRUCT && skd_type_input(whole, index, &input)) {
		const SKDIROperand operand = skd_ir_literal(input);
		return bto_build_value(build, SKD_IR_INPUT, type, &operand, 1);
	} else if (type->kind == SKD_TYPE_KIND_STRUCT && !skd_type_data(type)) {
		return bto_build_value(build, SKD_IR_UNDEF, type, SKD_NULLPTR, 0);
	}
	return bto_build_extract(build, type, value, index);
}

static SKDIROperand bto_build_construct(BTOBuild* build, const SKDType* type, SKDLength start) {
	const SKDLength count = skd_vec_length(build->values) - start;
	const SKDIROperand* const parts = build->values + start;
	const SKDIROperand value = bto_build_value(build, SKD_IR_CONSTRUCT, type, parts, count);
	skd_vec_resize(build->ctx, build->values, start);
	return value;
}

static void bto_build_jump(BTOBuild* build, SKDIROpcode opcode, SKDLength start) {
	const SKDLength count = skd_vec_length(build->values) - start;
	build->unreachable = true;
	skd_ir_build_terminator(&build->builder, opcode, build->values + start, count);
	skd_vec_resize(build->ctx, build->values, start);
}

static SKDIROperand bto_build_load(BTOBuild* build, SKDIROperand pointer) {
	const SKDType* const ref = skd_ir_builder_value_type(&build->builder, pointer.word);
	const SKDType* const type = skd_type_nonref(ref);
	return bto_build_value(build, SKD_IR_LOAD, type, &pointer, 1);
}

static SKDIROperand bto_build_read(BTOBuild* build, BTOASTNode* node) {
	const SKDIROperand value = bto_build_expression(build, node);
	return node->resolved->kind != SKD_TYPE_KIND_REFERENCE ? value : bto_build_load(build, value);
}

static SKDUint32 bto_build_file(const BTOASTNode* node) {
	const BTOASTNode* const target = bto_ast_expr(node)->target;
	return target && target->kind == BTO_AST_IMPORT ? SKD_IR_FILE_NONE : 0;
}

static SKDUint32 bto_build_global(BTOBuild* build, const BTOASTNode* node) {
	SKDIRBuilder* const builder = &build->builder;
	const SKDString name = bto_ast_ref(node)->name;
	const SKDType* const type = node->resolved;
	const SKDIRLinkage internal = SKD_IR_LINKAGE_INTERNAL;
	SKDIRGlobal* global = SKD_NULLPTR;
	SKDUint32 id = 0;
	if (skd_table_find_key(&build->globals_by_node, skd_hash_key(node), &id)) {
		return id;
	}
	id = (SKDUint32)skd_vec_length(builder->globals);
	skd_table_insert(build->ctx, &build->globals_by_node, skd_hash_key(node), id);
	if (node->kind == BTO_AST_CONST) {
		const SKDLanes values = node->constant->values;
		const SKDLength n_values = skd_slice_length(values);
		global = skd_ir_constant_define(builder, name, type, skd_slice_data(values), n_values);
	} else if (bto_ast_is_feature(node)) {
		global = skd_ir_global_declare(builder, name, type, SKD_IR_STORAGE_CONSTANT, internal);
	} else {
		global = skd_ir_global_declare(builder, name, type, SKD_IR_STORAGE_WORKGROUP, internal);
	}
	global->symbol.file = bto_build_file(node);
	return id;
}

static SKDIROperand bto_build_address(BTOBuild* build, const BTOASTNode* node, SKDSpace space) {
	const SKDUint32 global = bto_build_global(build, node);
	const SKDType* const ref = bto_build_intern_reference(build, node->resolved, space);
	const SKDIROperand operand = skd_ir_literal(global);
	return bto_build_value(build, SKD_IR_GLOBAL, ref, &operand, 1);
}

static void bto_build_declare(BTOBuild* build, const BTOASTNode* node, SKDIROperand value,
                              BTOBuildLocal kind)
{
	const BTOBuildVariable var = { value, kind };
	SKDUint32 found = 0;
	// The body of a const for is built once per round. Variable entries made for a node in an
	// earlier round are overwritten with the new value.
	if (skd_map_find(skd_pointer, &build->variables, node, &found)) {
		build->variables.values[found] = var;
		return;
	}
	skd_map_insert(build->ctx, skd_pointer, &build->variables, node, var);
}

static const SKDType* bto_build_template_type(BTOBuild* build, const BTOASTNode* fn) {
	SKDContext* const ctx = build->ctx;
	const SKDType* type = fn->resolved;
	const SKDTypes params = skd_type_params(type);
	const SKDArgs generics = skd_type_generics(type);
	const SKDLength arity = skd_slice_length(params);
	SKDTypeTable* const table = &build->builder.module->types;
	const SKDLength count = skd_slice_length(type->parts);
	SKDLength n_args = skd_slice_length(generics);
	if (!skd_type_takes_functions(type)) {
		return type;
	}
	SKDArena* const scratch = skd_acquire_scratch(ctx);
	const SKDType** const parts =
		SKD_ALLOC_ARRAY(ctx, &scratch->allocator, const SKDType*, count, false);
	SKDArg* const args = SKD_ALLOC_ARRAY(ctx, &scratch->allocator, SKDArg, n_args + arity, true);
	SKDType value = *type;
	SKDUint8 text[24];
	skd_memory_copy(parts, skd_slice_data(type->parts), sizeof *parts * count);
	skd_memory_copy(args, skd_slice_data(generics), sizeof *args * n_args);
	for (SKDLength i = 0; i < arity; i++) {
		const SKDType* signature = skd_slice_load(params, i);
		const SKDType* param = SKD_NULLPTR;
		SKDMemoryStream memory;
		if (signature->kind != SKD_TYPE_KIND_SIGNATURE) {
			continue;
		}
		skd_fmt(skd_memory_stream_init(&memory, skd_string_make(text, sizeof text)), "F{}", i);
		const SKDString name = skd_memory_stream_text(&memory);
		SKDType decl = skd_type_param(name, n_args, SKD_BOUND_ANY);
		decl.parts = skd_agg(SKDTypes){ &signature, 1 };
		skd_type_intern(table, ctx, decl, &param);
		args[n_args++] = skd_arg_of(param);
		parts[1 + i] = param;
	}
	value.parts = skd_agg(SKDTypes){ parts, count };
	value.args = skd_agg(SKDArgs){ args, n_args };
	skd_type_intern(table, ctx, value, &type);
	skd_release_scratch(ctx, scratch);
	return type;
}

static void bto_build_register(BTOBuild* build, SKDBool generic, const BTOASTNode* node) {
	BTOBuildNodes* const nodes = generic ? &build->templates : &build->functions;
	SKDUint32 found = 0;
	if (!skd_set_find(skd_pointer, nodes, node, &found)) {
		skd_set_insert(build->ctx, skd_pointer, nodes, node);
	}
}

SKDBool bto_build_find_function(const BTOBuild* build, const BTOASTNode* fn, SKDUint32* id) {
	const SKDIRModule* const module = build->builder.module;
	const SKDBool generic = bto_ast_templated(fn);
	const BTOBuildNodes* const nodes = generic ? &build->templates : &build->functions;
	const SKDIRFunctions built = generic ? module->templates : module->functions;
	return skd_set_find(skd_pointer, nodes, fn, id) && *id < skd_slice_length(built);
}

static void bto_build_store(BTOBuild* build, SKDIROperand pointer, SKDIROperand value) {
	const SKDIROperand operands[2] = { pointer, value };
	skd_ir_build(&build->builder, SKD_IR_STORE, operands, 2, SKD_NULLPTR, 0);
}

static void bto_build_declare_slot(BTOBuild* build, const BTOASTNode* node,
                                   const SKDIROperand* initial)
{
	const SKDType* const ref = bto_build_intern_reference(build, node->resolved, SKD_SPACE_THREAD);
	const SKDIROperand pointer = bto_build_value(build, SKD_IR_ALLOCA, ref, SKD_NULLPTR, 0);
	const SKDIROperand value = initial
		? *initial
		: bto_build_value(build, SKD_IR_UNDEF, node->resolved, SKD_NULLPTR, 0);
	SKDUint32 found = 0;
	const SKDBool indexed = skd_set_find(skd_pointer, &build->indexed, node, &found);
	const BTOBuildLocal kind = indexed ? BTO_BUILD_LOCAL_MEMORY : BTO_BUILD_LOCAL_SLOT;
	bto_build_store(build, pointer, value);
	bto_build_declare(build, node, pointer, kind);
}

// Bind images, samplers, and functions directly to the value given rather than storing them in a
// slot.
static void bto_build_bind(BTOBuild* build, const BTOASTNode* node, SKDIROperand value) {
	const SKDType* const type = node->resolved;
	const SKDBool handle = skd_type_is_handle(type) || type->kind == SKD_TYPE_KIND_SIGNATURE;
	if (type->kind == SKD_TYPE_KIND_REFERENCE || handle) {
		const BTOBuildLocal kind = handle ? BTO_BUILD_LOCAL_VALUE : BTO_BUILD_LOCAL_REFERENCE;
		bto_build_declare(build, node, value, kind);
	} else {
		bto_build_declare_slot(build, node, &value);
	}
}

static BTOBuildVariable* bto_build_find_variable(BTOBuild* build, const BTOASTNode* node) {
	SKDUint32 found = 0;
	return skd_map_find(skd_pointer, &build->variables, node, &found)
		? &build->variables.values[found]
		: SKD_NULLPTR;
}

static SKDIROperand bto_build_enumerator(BTOBuild* build, const BTOASTNode* node) {
	const SKDType* const type = node->resolved;
	const SKDEnums enums = type->as.enumeration.enums;
	const SKDSint64 value = skd_slice_addr(enums, bto_ast_ref(node)->index)->value;
	return skd_ir_build_number(&build->builder, type, value);
}

static SKDIROperand bto_build_literal(BTOBuild* build, const BTOASTNode* node, SKDBool negate) {
	const SKDString text = bto_ast_literal(node)->text;
	const SKDUint64 value = bto_lex_literal(bto_ast_op(node), text, node->resolved, negate);
	return skd_ir_build_literal(&build->builder, node->resolved, value);
}

static SKDIROperand bto_build_position(BTOBuild* build, const SKDType* enumeration,
                                       SKDIROperand key)
{
	SKDIRBuilder* const builder = &build->builder;
	const SKDEnums enums = enumeration->as.enumeration.enums;
	const SKDType* const integer = &SKD_TYPE_I32;
	const SKDType* const boolean = &SKD_TYPE_B32;
	SKDIROperand position = skd_ir_build_number(builder, integer, 0);
	for (SKDLength n = skd_slice_length(enums), i = 1; i < n; i++) {
		const SKDSint64 number = skd_slice_addr(enums, i)->value;
		const SKDIROperand value = skd_ir_build_number(builder, enumeration, number);
		const SKDIROperand same = bto_build_binary(build, SKD_IR_IEQ, boolean, key, value);
		const SKDIROperand index = skd_ir_build_number(builder, integer, (SKDSint64)i);
		const SKDIROperand operands[3] = { same, index, position };
		position = bto_build_value(build, SKD_IR_SELECT, integer, operands, 3);
	}
	return position;
}

static SKDIROperand bto_build_key(BTOBuild* build, BTOASTNode* node, BTOBuildRule make) {
	SKDUint32 found = 0;
	if (skd_map_find(skd_pointer, &build->keys, node, &found)) {
		return build->keys.values[found];
	}
	const SKDIROperand value = make(build, node);
	if (build->memoizing) {
		skd_map_insert(build->ctx, skd_pointer, &build->keys, node, value);
	}
	return value;
}

static SKDIROperand bto_build_index_key(BTOBuild* build, BTOASTNode* node, SKDBool* constant,
                                        SKDUint64* position)
{
	const SKDType* const base = skd_type_nonref(bto_ast_child(node, 0)->resolved);
	if (node->kind == BTO_AST_FIELD_EXPR) {
		*constant = true;
		*position = base->kind == SKD_TYPE_KIND_STRUCT
			? bto_ast_ref(node)->index
			: skd_char_lane(*skd_slice_data(bto_ast_ref(node)->name)) & 3;
		return SKD_IR_NONE;
	}
	BTOASTNode* const index = bto_ast_child(node, 1);
	const SKDIROperand key = bto_build_key(build, index, bto_build_expression);
	const SKDBool counted = base->kind == SKD_TYPE_KIND_ARRAY || base->kind == SKD_TYPE_KIND_VECTOR
	                     || base->kind == SKD_TYPE_KIND_MATRIX;
	const SKDType* const type = bto_ast_part_type(index, 0);
	const SKDIRLiteral literal = { type, skd_ir_literal_imm(type, key) };
	*constant = key.literal && !(counted && !skd_arg_known(*skd_slice_data(base->args)));
	if (*constant) {
		*position = literal.imm;
	}
	if (base->kind != SKD_TYPE_KIND_TABLE) {
		return key;
	}
	const SKDType* const enumeration = *skd_slice_data(base->parts);
	if (*constant && skd_type_key_find(enumeration, literal.imm, position)) {
		return key;
	} else if (enumeration->kind == SKD_TYPE_KIND_DOMAIN) {
		*constant = false;
		return skd_ir_build_cast(&build->builder, SKD_IR_RANK_VIRT, &SKD_TYPE_U32, key, enumeration);
	}
	// For enums numbered 0, 1, 2, and so on, the computed key is already the position. Otherwise the
	// position is found with a chain of selects.
	*constant = false;
	return enumeration->flags & SKD_TYPE_DENSE ? key : bto_build_position(build, enumeration, key);
}

static SKDIROperand bto_build_keyed(BTOBuild* build, SKDIROpcode opcode, const SKDType* type,
                                    BTOASTNode* node, SKDIROperand* operands, SKDLength count)
{
	SKDUint64 position = 0;
	SKDBool constant = false;
	operands[count] = bto_build_index_key(build, node, &constant, &position);
	if (constant) {
		operands[count] = bto_build_index(build, position);
		return bto_build_value(build, opcode, type, operands, count + 1);
	}
	const SKDLocation at = bto_ast_child(node, 1)->location[0];
	const SKDLocation location = skd_ir_builder_locate(&build->builder, at);
	const SKDIROperand value = bto_build_value(build, opcode, type, operands, count + 1);
	skd_ir_builder_locate(&build->builder, location);
	return value;
}

static void bto_build_items(BTOBuild* build, BTOASTNodes items, SKDLength first) {
	for (SKDLength n = skd_slice_length(items), i = first; i < n; i++) {
		bto_build_item(build, skd_slice_load(items, i));
	}
}

// img[x, y] -> the i32x2 { x, y } that image instructions use
static SKDIROperand bto_build_coordinate(BTOBuild* build, BTOASTNode* node) {
	SKDIRBuilder* const builder = &build->builder;
	const SKDType* const image = skd_type_nonref(bto_ast_child(node, 0)->resolved);
	const SKDLength start = skd_vec_length(build->values);
	const SKDType* const i32 = &SKD_TYPE_I32;
	const SKDUint32 lanes = skd_type_coordinates(image);
	const SKDType* type = SKD_NULLPTR;
	skd_type_intern_vector(&builder->module->types, build->ctx, i32->as.scalar, lanes, &type);
	// The vector spread into img[...v] is converted whole rather than lane by lane.
	BTOASTNode* const first = bto_ast_child(node, 1);
	const SKDType* const spread = first->kind == BTO_AST_SPREAD
		? skd_type_nonref(first->resolved)
		: SKD_NULLPTR;
	if (spread && spread->kind == SKD_TYPE_KIND_VECTOR && skd_type_length(spread) == lanes) {
		const SKDIROperand value = bto_build_read(build, bto_ast_child(first, 0));
		bto_build_items(build, bto_ast_children(node), 2);
		return skd_ir_build_convert(builder, value, spread, type);
	}
	bto_build_items(build, bto_ast_children(node), 1);
	const SKDIROperand level = skd_vec_length(build->values) - start > lanes
		? build->values[start + lanes]
		: SKD_IR_NONE;
	skd_vec_resize(build->ctx, build->values, start + lanes);
	// An integer literal is already the i32 it converts to.
	for (SKDLength n = skd_vec_length(build->values), i = start; i < n; i++) {
		const SKDIROperand value = build->values[i];
		const SKDType* const from = value.literal
			? i32
			: skd_ir_builder_value_type(builder, value.word);
		build->values[i] = skd_ir_build_convert(builder, value, from, i32);
	}
	const SKDIROperand coordinate = lanes == 1
		? build->values[start]
		: bto_build_value(build, SKD_IR_CONSTRUCT, type, build->values + start, lanes);
	skd_vec_resize(build->ctx, build->values, start);
	if (!skd_ir_is_none(level)) {
		bto_build_push(build, level);
	}
	return coordinate;
}

static SKDBool bto_build_is_texel(const BTOASTNode* node) {
	if (node->kind != BTO_AST_INDEX) {
		return false;
	}
	const SKDType* const base = skd_type_nonref(bto_ast_child(node, 0)->resolved);
	return base->kind == SKD_TYPE_KIND_IMAGE && !base->as.image.layered;
}

static SKDBool bto_build_is_sample(const BTOASTNode* node) {
	const BTOASTNode* const texel = node->kind == BTO_AST_INDEX
		? bto_ast_child(node, 0)
		: SKD_NULLPTR;
	return texel && bto_build_is_texel(texel)
	    && skd_type_nonref(bto_ast_child(texel, 0)->resolved)->as.image.multisampled;
}

static SKDIROperand bto_build_texel(BTOBuild* build, BTOASTNode* node, SKDIROperand texel) {
	SKDIRBuilder* const builder = &build->builder;
	const SKDBool sampled = bto_build_is_sample(node);
	BTOASTNode* const at = sampled ? bto_ast_child(node, 0) : node;
	SKDArray(SKDIROperand, 4) operands;
	skd_array_init(operands);
	const SKDLength start = skd_vec_length(build->values);
	skd_array_push(operands, bto_build_read(build, bto_ast_child(at, 0)));
	skd_array_push(operands, bto_build_key(build, at, bto_build_coordinate));
	if (!skd_ir_is_none(texel)) {
		skd_array_push(operands, texel);
	}
	const SKDLocation location = builder->insertion.location;
	if (skd_vec_length(build->values) > start) {
		skd_array_push(operands, build->values[start]);
		skd_vec_resize(build->ctx, build->values, start);
	}
	if (sampled) {
		BTOASTNode* const index = bto_ast_child(node, 1);
		const SKDIROperand sample = bto_build_key(build, index, bto_build_expression);
		if (!sample.literal) {
			skd_ir_builder_locate(builder, index->location[0]);
		}
		skd_array_push(operands, sample);
	}
	const SKDIROperand* const data = skd_array_begin(operands);
	const SKDLength count = skd_array_length(operands);
	SKDIROperand value = SKD_IR_NONE;
	if (!skd_ir_is_none(texel)) {
		skd_ir_build(builder, SKD_IR_IMGSTORE, data, count, SKD_NULLPTR, 0);
	} else {
		value = bto_build_value(build, SKD_IR_IMGLOAD, node->resolved, data, count);
	}
	skd_ir_builder_locate(builder, location);
	return value;
}

static SKDIROperand bto_build_component(BTOBuild* build, const SKDType* scalar, SKDIROperand vector,
                                        SKDUint8 c)
{
	return c == '0' || c == '1'
		? skd_ir_build_number(&build->builder, scalar, c - '0')
		: bto_build_extract(build, scalar, vector, skd_char_lane(c) & 3);
}

static SKDIROperand bto_build_swizzle(BTOBuild* build, const BTOASTNode* node, SKDIROperand vector)
{
	const SKDString name = bto_ast_ref(node)->name;
	const SKDType* const source = skd_type_nonref(bto_ast_child(node, 0)->resolved);
	const SKDLength start = skd_vec_length(build->values);
	const SKDType* const scalar = skd_type_scalar_part(source);
	if (skd_string_length(name) == 1) {
		return bto_build_component(build, scalar, vector, *skd_slice_data(name));
	}
	// Swizzles with a 0 or 1 in them are built one lane at a time since only lanes can be encoded in
	// a shuffle mask.
	if (skd_string_until(name, SKD_STRING("01")) == skd_string_length(name)) {
		SKDUint32 lanes = 0;
		for (SKDLength n = skd_string_length(name), i = 0; i < n; i++) {
			lanes |= (skd_char_lane(skd_slice_load(name, i)) & 3) << (i * 2);
		}
		const SKDIROperand operands[2] = { vector, skd_ir_literal(lanes) };
		return bto_build_value(build, SKD_IR_SHUFFLE, node->resolved, operands, 2);
	}
	for skd_slice_each(const SKDUint8, elem, name) {
		bto_build_push(build, bto_build_component(build, scalar, vector, *elem));
	}
	return bto_build_construct(build, node->resolved, start);
}

static SKDBool bto_build_is_buffer(BTOBuild* build, SKDIROperand value) {
	return value.literal
	    && skd_ir_bind_is_buffer((SKDIRBind)build->builder.globals[value.word]->binding.kind);
}

static SKDIROperand bto_build_input(BTOBuild* build, SKDIROperand input) {
	if (!input.literal) {
		return input;
	}
	const SKDIRGlobal* const global = build->builder.globals[input.word];
	const SKDIRBind kind = (SKDIRBind)global->binding.kind;
	const SKDType* const type = skd_ir_bind_is_handle(kind)
		? global->symbol.type
		: bto_build_intern_reference(build, global->symbol.type, skd_ir_bind_space(kind));
	return bto_build_value(build, SKD_IR_GLOBAL, type, &input, 1);
}

static SKDBool bto_build_find_input(BTOBuild* build, const BTOASTNode* node, SKDIROperand* value) {
	const BTOASTNode* const base = bto_ast_child(node, 0);
	if (node->kind != BTO_AST_FIELD_EXPR || base->kind != BTO_AST_IDENT) {
		return false;
	}
	const BTOBuildVariable* const var = bto_build_find_variable(build, bto_ast_expr(base)->target);
	if (!var || var->kind != BTO_BUILD_LOCAL_INPUTS) {
		return false;
	}
	*value = build->inputs[bto_ast_ref(node)->index];
	return true;
}

static SKDBool bto_build_dynamic(const BTOASTNode* index) {
	const BTOASTNode* const target = bto_ast_named(index);
	if (index->kind == BTO_AST_LIT_INT || index->kind == BTO_AST_SELECTOR) {
		return false;
	}
	return !target || target->kind != BTO_AST_CONST || bto_ast_per_instance(target);
}

static void bto_build_mark_indexed(BTOBuild* build, const BTOASTNode* target) {
	SKDBool dynamic = false;
	SKDUint32 found = 0;
	for (; target->kind == BTO_AST_INDEX || target->kind == BTO_AST_FIELD_EXPR;
		target = bto_ast_child(target, 0))
	{
		const SKDTypeKind kind = skd_type_nonref(bto_ast_child(target, 0)->resolved)->kind;
		const SKDBool counted = kind == SKD_TYPE_KIND_ARRAY || kind == SKD_TYPE_KIND_TABLE;
		if (target->kind == BTO_AST_INDEX && counted && bto_build_dynamic(bto_ast_child(target, 1))) {
			dynamic = true;
		}
	}
	const BTOASTNode* const decl = bto_ast_named(target);
	if (dynamic && decl && !skd_set_find(skd_pointer, &build->indexed, decl, &found)) {
		skd_set_insert(build->ctx, skd_pointer, &build->indexed, decl);
	}
}

static void bto_build_find_indexed(BTOBuild* build, const BTOASTNode* node) {
	if (!node) {
		return;
	} else if (node->kind == BTO_AST_ASSIGN || node->kind == BTO_AST_REF) {
		bto_build_mark_indexed(build, bto_ast_child(node, 0));
	}
	for (SKDLength n = node->count, i = 0; i < n; i++) {
		bto_build_find_indexed(build, bto_ast_child(node, i));
	}
}

static SKDBool bto_build_addressed(BTOBuild* build, const BTOASTNode* target) {
	SKDBool dynamic = false;
	for (; target->kind == BTO_AST_INDEX || target->kind == BTO_AST_FIELD_EXPR;
		target = bto_ast_child(target, 0))
	{
		const SKDType* const base = bto_ast_child(target, 0)->resolved;
		const SKDBool image = skd_type_nonref(base)->kind == SKD_TYPE_KIND_IMAGE;
		if ((target->kind == BTO_AST_INDEX && image) || bto_build_is_sample(target)) {
			return false;
		}
		// Swizzles of two or more lanes are stored by rebuilding the vector and storing it whole.
		if (target->kind == BTO_AST_FIELD_EXPR && skd_type_nonref(base)->kind != SKD_TYPE_KIND_STRUCT
		 && skd_string_length(bto_ast_ref(target)->name) != 1)
		{
			return false;
		} else if (base->kind == SKD_TYPE_KIND_REFERENCE) {
			// Behind a reference or a buffer, only the part written to is stored. The rest could be
			// changing concurrently.
			return true;
		}
		SKDIROperand input = SKD_IR_NONE;
		if (bto_build_find_input(build, target, &input)) {
			return bto_build_is_buffer(build, input);
		}
		if (target->kind == BTO_AST_INDEX && bto_build_dynamic(bto_ast_child(target, 1))) {
			dynamic = true;
		}
	}
	if (target->kind == BTO_AST_DEREF) {
		return true;
	} else if (target->kind != BTO_AST_IDENT) {
		return false;
	}
	const BTOASTNode* const decl = bto_ast_expr(target)->target;
	const BTOBuildVariable* const var = bto_build_find_variable(build, decl);
	if (var) {
		return var->kind == BTO_BUILD_LOCAL_MEMORY;
	}
	return dynamic && decl->kind == BTO_AST_CONST;
}

static SKDIROperand bto_build_member(BTOBuild* build, BTOASTNode* node) {
	BTOASTNode* const base = bto_ast_child(node, 0);
	const SKDType* const type = skd_type_nonref(base->resolved);
	const SKDBool field = node->kind == BTO_AST_FIELD_EXPR;
	SKDIROperand aggregate = SKD_IR_NONE;
	const BTOASTNode* const target = bto_ast_named(base);
	SKDUint32 input = 0;
	if (field && node->resolved->kind == SKD_TYPE_KIND_ENUM && bto_ast_is_type(target)) {
		return bto_build_enumerator(build, node);
	} else if (field && type->kind == SKD_TYPE_KIND_STRUCT
	        && skd_type_input(type, bto_ast_ref(node)->index, &input))
	{
		const SKDIROperand operand = skd_ir_literal(input);
		return bto_build_value(build, SKD_IR_INPUT, node->resolved, &operand, 1);
	} else if (bto_build_find_input(build, node, &aggregate)) {
		// Buffer fields are references. Other fields are plain values.
		const SKDIROperand value = bto_build_input(build, aggregate);
		return bto_build_is_buffer(build, aggregate) ? bto_build_load(build, value) : value;
	}
	aggregate = bto_build_read(build, base);
	if (field && type->kind != SKD_TYPE_KIND_STRUCT) {
		return bto_build_swizzle(build, node, aggregate);
	}
	SKDIROperand operands[2] = { aggregate, SKD_IR_NONE };
	const SKDIROpcode opcode = type->kind == SKD_TYPE_KIND_IMAGE ? SKD_IR_LAYER : SKD_IR_EXTRACT;
	return bto_build_keyed(build, opcode, node->resolved, node, operands, 1);
}

static const SKDType* bto_build_function_type(BTOBuild* build, const BTOASTNode* reference) {
	const SKDLength count = reference->count;
	SKDArena* const scratch = skd_acquire_scratch(build->ctx);
	SKDArg* const args = SKD_ALLOC_ARRAY(build->ctx, &scratch->allocator, SKDArg, count + 1, false);
	const SKDType* type = reference->resolved;
	SKDType value = skd_type_compose(SKD_TYPE_KIND_FUNCTION, &type, 1);
	if (reference->kind == BTO_AST_INSTANCE) {
		value.args = skd_type_generics(bto_ast_child(reference, 0)->resolved);
	} else {
		for (SKDLength i = 0; i < count; i++) {
			args[i] = bto_ast_arg(bto_ast_child(reference, i));
		}
		value.args = skd_agg(SKDArgs){ args, count };
	}
	value.as.function = bto_ast_ref(bto_ast_expr(reference)->target)->name;
	skd_type_intern(&build->builder.module->types, build->ctx, value, &type);
	skd_release_scratch(build->ctx, scratch);
	return type;
}

static SKDIROperand bto_build_name(BTOBuild* build, const SKDType* type) {
	SKDUint32 id = 0;
	skd_ir_name_type(build->builder.module, build->ctx, type, &id);
	return skd_ir_literal(id);
}

static const BTOASTNode* bto_build_designator(const BTOASTNode* node) {
	const BTOASTNode* const target = bto_ast_named(node);
	return target && target->kind == BTO_AST_CONST ? bto_ast_expr(target)->target : node;
}

static SKDIROperand bto_build_callable(BTOBuild* build, const BTOASTNode* node,
                                       const BTOBuildVariable* var)
{
	return var
		? var->value
		: bto_build_name(build, bto_build_function_type(build, bto_build_designator(node)));
}

static SKDIROperand bto_build_use(BTOBuild* build, const BTOBuildVariable* var) {
	return var->kind == BTO_BUILD_LOCAL_SLOT || var->kind == BTO_BUILD_LOCAL_MEMORY
		? bto_build_load(build, var->value)
		: var->value;
}

static SKDIROperand bto_build_ident(BTOBuild* build, const BTOASTNode* node) {
	const BTOASTNode* const target = bto_ast_expr(node)->target;
	const BTOBuildVariable* const var = bto_build_find_variable(build, target);
	if (target->kind == BTO_AST_GENERIC) {
		const SKDLength generic = target->resolved->as.param.index;
		return skd_ir_value((SKDIRValue)(generic - build->first) + 1);
	} else if (node->resolved->kind == SKD_TYPE_KIND_SIGNATURE) {
		return bto_build_callable(build, node, var);
	} else if (!var) {
		const SKDType* const type = node->resolved;
		const SKDConst* const value = node->constant ? node->constant : target->constant;
		return skd_type_underlying(type)->kind == SKD_TYPE_KIND_SCALAR
			? skd_ir_build_literal(&build->builder, type, *skd_slice_data(value->values))
			: bto_build_load(build, bto_build_address(build, target, SKD_SPACE_CONSTANT));
	}
	return bto_build_use(build, var);
}

static SKDIROperand bto_build_place(BTOBuild* build, BTOASTNode* node) {
	SKDIROperand pointer = SKD_IR_NONE;
	if (node->kind == BTO_AST_DEREF) {
		return bto_build_expression(build, bto_ast_child(node, 0));
	} else if (node->kind == BTO_AST_REF) {
		return bto_build_place(build, bto_ast_child(node, 0));
	} else if (node->kind == BTO_AST_IDENT) {
		const BTOASTNode* const decl = bto_ast_expr(node)->target;
		const BTOBuildVariable* const var = bto_build_find_variable(build, decl);
		if (var && var->kind != BTO_BUILD_LOCAL_VALUE) {
			return var->value;
		} else if (!var && decl->kind == BTO_AST_CONST) {
			return bto_build_address(build, decl, SKD_SPACE_CONSTANT);
		}
	} else if (node->kind == BTO_AST_INDEX || node->kind == BTO_AST_FIELD_EXPR) {
		if (!bto_build_find_input(build, node, &pointer)) {
			const SKDIROperand root = bto_build_place(build, bto_ast_child(node, 0));
			const SKDType* parts[2] = { node->resolved, SKD_NULLPTR };
			const SKDType* reference = SKD_NULLPTR;
			SKDIROperand operands[2] = { root, SKD_IR_NONE };
			parts[1] = skd_type_space_of(skd_ir_builder_value_type(&build->builder, root.word));
			const SKDType ref = skd_type_compose(SKD_TYPE_KIND_REFERENCE, parts, 2);
			skd_type_intern(&build->builder.module->types, build->ctx, ref, &reference);
			return bto_build_keyed(build, SKD_IR_ACCESS, reference, node, operands, 1);
		} else if (bto_build_is_buffer(build, pointer)) {
			return bto_build_input(build, pointer);
		}
	}
	return bto_build_fail(build, node->location[0], "this has no place in memory");
}

static SKDIROperand bto_build_comparable(const SKDType* type, SKDIROperand operand, SKDBool real) {
	return real
		? skd_ir_literal(operand.word)
		: skd_ir_literal_of(&SKD_TYPE_I64, skd_ir_literal_imm(type, operand));
}

static SKDIROperand bto_build_operation(BTOBuild* build, BTOTokenKind token, const SKDType* type,
                                        const SKDType* left, const SKDType* right, SKDIROperand lhs,
                                        SKDIROperand rhs)
{
	const SKDOperator op = bto_token_operator(token);
	SKDIROperand operands[3] = { skd_ir_literal(op), lhs, rhs };
	const SKDUint32 count = right ? 2 : 1;
	SKDArg cols;
	SKDArg rows;
	if (op == SKD_OPERATOR_MUL && right && skd_type_product(left, right, &cols, &rows)) {
		return bto_build_value(build, SKD_IR_MFMUL, type, operands + 1, 2);
	} else if (skd_type_is_generic(left)) {
		if (right && lhs.literal && rhs.literal) {
			const SKDBool real = skd_type_kinds(left) == 1u << SKD_SCALAR_KIND_FLOAT;
			const SKDIROperand pair[2] = {
				bto_build_comparable(left, lhs, real), bto_build_comparable(right, rhs, real)
			};
			const SKDScalarKind kind = real ? SKD_SCALAR_KIND_FLOAT : SKD_SCALAR_KIND_SINT;
			SKDIROperand folded;
			if (skd_ir_fold_compare(skd_ir_pick(op, kind, 2), pair, &folded)) {
				return folded;
			}
		}
		return bto_build_value(build, SKD_IR_PICK_CONST, type, operands, count + 1);
	}
	const SKDIROpcode opcode = op == SKD_OPERATOR_AT && rhs.literal
		? SKD_IR_SIMDBROADCAST
		: skd_ir_pick(op, skd_type_scalar_of(left).kind, count);
	return bto_build_value(build, opcode, type, operands + 1, count);
}

static SKDIROpcode bto_build_callee(BTOBuild* build, const BTOASTNode* call, SKDUint32* id) {
	const BTOASTNode* const fn = bto_ast_expr(call)->target;
	const SKDUint32 opcode = bto_ast_opcode(fn);
	if (opcode) {
		// min(a, b) -> imin a, b
		return (SKDIROpcode)opcode;
	}
	skd_set_find(skd_pointer, &build->functions, fn, id);
	return SKD_IR_CALL;
}

static SKDLength bto_build_masked(BTOBuild* build, const BTOASTNode* call, const SKDType* callee,
                                  const SKDIROperand* args, SKDLength count, SKDIROperand* operands)
{
	const SKDType* const* const params = skd_slice_data(skd_type_params(callee));
	SKDUint32 mask = 0;
	SKDLength n_operands = 0;
	for (SKDLength i = 0; i < count; i++) {
		const SKDType* const param = params[i];
		const SKDUint32 bit = param->kind == SKD_TYPE_KIND_STRUCT ? param->as.structure.operand : 0;
		mask |= bit;
		if (bit == 0) {
			operands[n_operands++] = args[i];
		}
	}
	operands[n_operands++] = skd_ir_literal(mask);
	for (SKDUint32 bit = 1; bit != 0 && bit <= mask; bit <<= 1) {
		if ((mask & bit) == 0) {
			continue;
		}
		for (SKDLength i = 0; i < count; i++) {
			const SKDType* const group = params[i];
			if (group->kind != SKD_TYPE_KIND_STRUCT || group->as.structure.operand != bit) {
				continue;
			} else if (!skd_type_is_const_param_at(callee, i)) {
				for (SKDLength n = skd_type_length(group), j = 0; j < n; j++) {
					const SKDType* const field = skd_type_member(group, j);
					operands[n_operands++] = bto_build_extract(build, field, args[i], j);
				}
				continue;
			}
			const BTOASTPart arg = bto_ast_find_arg(call, i);
			const SKDUint64* const values = bto_ast_part_values(&arg);
			SKDLength at = 0;
			for (SKDLength n = skd_type_length(group), j = 0; j < n; j++) {
				const SKDType* const field = skd_type_member(group, j);
				operands[n_operands++] = skd_ir_build_folded(&build->builder, field, values, &at);
			}
		}
	}
	return n_operands;
}

static void bto_build_fold_const_args(BTOBuild* build, const BTOASTNode* call,
                                      const SKDType* callee, SKDIROperand* operands)
{
	for bto_ast_each_arg(it, call) {
		if (!skd_type_is_const_param_at(callee, it.slot)) {
			continue;
		}
		const SKDType* const param = skd_slice_load(skd_type_params(callee), it.slot);
		SKDLength at = 0;
		operands[it.slot] = skd_ir_build_folded(&build->builder, param, bto_ast_part_values(&it), &at);
	}
}

static SKDUint32 bto_build_results(const BTOASTNode* call) {
	const SKDType* const result = skd_type_result(bto_ast_child(call, 0)->resolved);
	return result->kind == SKD_TYPE_KIND_TUPLE ? (SKDUint32)skd_slice_length(result->parts) : 1;
}

static const SKDType* bto_build_bind_functions(BTOBuild* build, const SKDType* generic,
                                               const SKDType* callee,
                                               const SKDType* const* functions)
{
	const SKDArgs generics = skd_type_generics(callee);
	const SKDLength n_args = skd_slice_length(generic->args);
	SKDArena* const scratch = skd_acquire_scratch(build->ctx);
	SKDArg* const args = SKD_ALLOC_ARRAY(build->ctx, &scratch->allocator, SKDArg, n_args + 1, true);
	const SKDType* instance = callee;
	SKDLength first = 0;
	skd_type_static_first(generic, &first);
	skd_memory_copy(args, skd_slice_data(generics), sizeof *args * skd_slice_length(generics));
	for (SKDLength i = first; i < n_args; i++) {
		args[i] = skd_arg_of(functions[i - first]);
	}
	skd_type_substitute(&build->builder.module->types, build->ctx, generic, args, &instance);
	skd_release_scratch(build->ctx, scratch);
	return instance;
}

static const SKDType* bto_build_instance(BTOBuild* build, const BTOASTNode* call,
                                         const SKDType* callee, const SKDIROperand* args,
                                         SKDIROperand* operands, SKDUint32* arity)
{
	const BTOASTNode* const target = bto_ast_expr(call)->target;
	const SKDIRModule* const module = build->builder.module;
	const SKDType* functions[SKD_IR_LIMIT];
	SKDLength n_functions = 0;
	if (bto_build_designator(bto_ast_child(call, 0))->kind == BTO_AST_INSTANCE) {
		skd_memory_copy(operands, args, sizeof *operands * *arity);
		return callee;
	}
	const SKDType* const generic = bto_build_template_type(build, target);
	const SKDTypes params = skd_type_params(generic);
	*arity = 0;
	for skd_slice_enumerate(i, params) {
		if (args && !skd_type_is_static(generic, i)) {
			operands[(*arity)++] = args[i];
		} else if (!skd_type_is_function(skd_slice_load(params, i))) {
			continue;
		} else if (args) {
			functions[n_functions++] = skd_slice_load(module->named, args[i].word);
		} else {
			const BTOASTNode* const arg = bto_build_designator(bto_ast_child(call, i + 1));
			functions[n_functions++] = bto_build_function_type(build, arg);
		}
	}
	return generic == target->resolved
		? callee
		: bto_build_bind_functions(build, generic, callee, functions);
}

const SKDType* bto_build_instance_of(BTOBuild* build, const BTOASTNode* call) {
	SKDUint32 arity = 0;
	const SKDType* const callee = bto_ast_child(call, 0)->resolved;
	return bto_build_instance(build, call, callee, SKD_NULLPTR, SKD_NULLPTR, &arity);
}

static void bto_build_enter(BTOBuild* build) {
	BTOBuildScope scope;
	skd_acquire_scratch_map(build->ctx, &scope, 4);
	skd_vec_push(build->ctx, build->scopes, scope);
}

static void bto_build_leave(BTOBuild* build) {
	BTOBuildScope scope = skd_vec_pop(build->scopes);
	skd_release_scratch_map(build->ctx, &scope);
}

static void bto_build_with(BTOBuild* build, const BTOASTNode* node) {
	BTOBuildScope* const scope = &skd_vec_last(build->scopes);
	SKDUint32 found = 0;
	if (skd_map_find(skd_pointer, scope, node->resolved, &found)) {
		scope->values[found] = node;
	} else {
		skd_map_insert(build->ctx, skd_pointer, scope, node->resolved, node);
	}
}

static SKDIROperand bto_build_find_context(BTOBuild* build, const SKDType* context) {
	SKDUint32 found = 0;
	for (SKDLength i = skd_vec_length(build->scopes); i-- > 0;) {
		if (skd_map_find(skd_pointer, &build->scopes[i], context, &found)) {
			const BTOASTNode* const node = build->scopes[i].values[found];
			return bto_build_use(build, bto_build_find_variable(build, node));
		}
	}
	return bto_build_value(build, SKD_IR_UNDEF, context, SKD_NULLPTR, 0);
}

static void bto_build_contexts(BTOBuild* build, const SKDType* callee) {
	const SKDType* const signature = skd_type_signature(callee);
	const SKDLength first = 1 + skd_type_contexts_first(signature);
	for (SKDLength n = 1 + signature->as.signature.arity, i = first; i < n; i++) {
		bto_build_push(build, bto_build_find_context(build, skd_slice_load(signature->parts, i)));
	}
}

static void bto_build_break_unless(BTOBuild* build, SKDIROperand go, SKDIRScope scope);

static const struct {
	SKDString   name;
	SKDIROpcode opcode;
} BTO_BUILD_HIT_FIELDS[] = {
#define BTO(text, opcode, ...) { SKD_STRING_INIT(text), SKD_IR_##opcode },
#include "tab/hit.inl"
};

static SKDIROperand bto_build_hit(BTOBuild* build, const SKDType* hit, SKDIROperand query,
                                  SKDUint32 committed)
{
	SKDIRBuilder* const builder = &build->builder;
	const SKDLength start = skd_vec_length(build->values);
	const SKDIROperand operands[2] = { query, skd_ir_literal(committed) };
	for (SKDLength n = skd_type_length(hit), i = 0; i < n; i++) {
		const SKDType* const field = skd_type_member(hit, i);
		SKDIROpcode getter = SKD_IR_NOP;
		for (SKDLength k = 0; getter == SKD_IR_NOP && k < SKD_COUNTOF(BTO_BUILD_HIT_FIELDS); k++) {
			if (skd_string_equal(hit->as.structure.names[i], BTO_BUILD_HIT_FIELDS[k].name)) {
				getter = BTO_BUILD_HIT_FIELDS[k].opcode;
			}
		}

		SKDIROperand value;
		if (getter == SKD_IR_RQTYPE && !committed) {
			value = skd_ir_build_b32(builder, 1);
		} else if (getter == SKD_IR_RQTYPE) {
			const SKDIROperand kind = bto_build_value(build, getter, &SKD_TYPE_U32, operands, 2);
			value = bto_build_binary(build, SKD_IR_INE, field, kind, skd_ir_build_u32(builder, 0));
		} else {
			value = bto_build_value(build, getter, field, operands, 2);
		}
		bto_build_push(build, value);
	}
	return bto_build_construct(build, hit, start);
}

static SKDIROperand bto_build_ray_part(BTOBuild* build, SKDIROperand ray, const SKDType* type,
                                       SKDLength index)
{
	const SKDType* const part = skd_type_member(type, index);
	const SKDIROperand value = bto_build_extract(build, part, ray, index);
	if (skd_type_scalar_part(part) == &SKD_TYPE_F32) {
		return value;
	}
	const SKDScalarType f32 = SKD_TYPE_F32.as.scalar;
	const SKDType* wide = &SKD_TYPE_F32;
	if (part->kind == SKD_TYPE_KIND_VECTOR) {
		skd_type_intern_vector(&build->builder.module->types, build->ctx, f32, 3, &wide);
	}
	return skd_ir_build_convert(&build->builder, value, part, wide);
}

// trace world, ray, mask, flags, rest -> q = rayquery; loop { if !rqproceed q break; if the
// candidate is a triangle and any_hit(candidate, rest) { rqconfirm q } continue }, then the
// committed hit. Without an any_hit function every triangle is opaque.
static SKDIROperand bto_build_trace(BTOBuild* build, const SKDType* callee,
                                    const SKDIROperand* args, SKDLength count)
{
	SKDIRBuilder* const builder = &build->builder;
	const SKDType* const hit = skd_type_result(callee);
	const SKDType* const ray = skd_slice_load(skd_type_params(callee), 1);
	const BTOASTNode* const any_hit = bto_ast_any_hit(build->ast);
	SKDUint32 id = 0;
	const SKDBool calls = any_hit && skd_set_find(skd_pointer, &build->functions, any_hit, &id);
	const SKDType* query = SKD_NULLPTR;
	skd_type_intern(&builder->module->types, build->ctx,
		skd_type_compose(SKD_TYPE_KIND_RAYQUERY, SKD_NULLPTR, 0), &query);
	const SKDIROperand opaque = skd_ir_build_u32(builder, calls ? 0 : SKD_IR_RAY_OPAQUE);
	const SKDIROperand flags = count >= 4
		? bto_build_binary(build, SKD_IR_BOR, &SKD_TYPE_U32, args[3], opaque)
		: opaque;
	const SKDIROperand operands[7] = {
		args[0],
		flags,
		count >= 3 ? args[2] : skd_ir_build_u32(builder, 0xff),
		bto_build_ray_part(build, args[1], ray, 0),
		bto_build_ray_part(build, args[1], ray, 2),
		bto_build_ray_part(build, args[1], ray, 1),
		bto_build_ray_part(build, args[1], ray, 3),
	};
	const SKDIROperand q = bto_build_value(build, SKD_IR_RAYQUERY, query, operands, 7);
	const SKDUint32 body = skd_ir_build_loop(builder, SKD_IR_SCOPE_THREAD);
	skd_ir_block_begin(builder, body);
	const SKDIROperand more = bto_build_value(build, SKD_IR_RQPROCEED, &SKD_TYPE_B32, &q, 1);
	bto_build_break_unless(build, more, SKD_IR_SCOPE_THREAD);
	if (calls) {
		const SKDIROperand candidate[2] = { q, skd_ir_literal(0) };
		const SKDIROperand kind = bto_build_value(build, SKD_IR_RQTYPE, &SKD_TYPE_U32, candidate, 2);
		const SKDIROperand triangle =
			bto_build_binary(build, SKD_IR_IEQ, &SKD_TYPE_B32, kind,
				skd_ir_build_u32(builder, SKD_IR_CANDIDATE_TRIANGLE));
		const SKDUint32 then = skd_ir_build_if(builder, triangle, SKD_IR_SCOPE_THREAD);
		skd_ir_block_begin(builder, then);
		SKDIROperand call[SKD_IR_LIMIT];
		const SKDLength rest = count > 4 ? count - 4 : 0;
		call[0] = skd_ir_literal(id);
		call[1] = bto_build_hit(build, hit, q, 0);
		skd_memory_copy(call + 2, args + 4, sizeof(SKDIROperand) * rest);
		const SKDType* const accepted = &SKD_TYPE_B32;
		const SKDIRInst* const inst =
			skd_ir_build(builder, SKD_IR_CALL, call, 2 + rest, &accepted, 1);
		const SKDUint32 confirm = skd_ir_build_if(builder, skd_ir_value(skd_ir_result(inst)),
			SKD_IR_SCOPE_THREAD);
		skd_ir_block_begin(builder, confirm);
		skd_ir_build(builder, SKD_IR_RQCONFIRM, &q, 1, SKD_NULLPTR, 0);
		skd_ir_build_terminator(builder, SKD_IR_YIELD, SKD_NULLPTR, 0);
		skd_ir_block_end(builder);
		skd_ir_block_begin(builder, confirm + 1);
		skd_ir_build_terminator(builder, SKD_IR_YIELD, SKD_NULLPTR, 0);
		skd_ir_block_end(builder);
		skd_ir_build_terminator(builder, SKD_IR_YIELD, SKD_NULLPTR, 0);
		skd_ir_block_end(builder);
		skd_ir_block_begin(builder, then + 1);
		skd_ir_build_terminator(builder, SKD_IR_YIELD, SKD_NULLPTR, 0);
		skd_ir_block_end(builder);
	}
	skd_ir_build_terminator(builder, SKD_IR_CONTINUE, SKD_NULLPTR, 0);
	skd_ir_block_end(builder);
	return bto_build_hit(build, hit, q, 1);
}

// Build a call from the arguments after start and return its first result. The others are the
// values after it.
static SKDIROperand bto_build_call(BTOBuild* build, BTOASTNode* call, SKDLength start) {
	SKDIRBuilder* const builder = &build->builder;
	BTOASTNode* const callee = bto_ast_child(call, 0);
	const SKDType* const type = callee->resolved;
	bto_build_contexts(build, type);
	const SKDType* const result = skd_type_result(type);
	const SKDType* const* const types = result->kind == SKD_TYPE_KIND_TUPLE
		? skd_slice_data(result->parts)
		: &result;
	const SKDUint32 results = bto_build_results(call);
	const SKDLength count = skd_vec_length(build->values) - start;
	const BTOASTNode* const target = bto_ast_expr(call)->target;
	SKDIROperand operands[SKD_IR_LIMIT];
	SKDUint32 id = 0;
	if (target && bto_ast_intrinsic(target) == SKD_IR_INTRINSIC_TRACE) {
		skd_memory_copy(operands, build->values + start, sizeof(SKDIROperand) * count);
		return bto_build_trace(build, type, operands, count);
	} else if (!target) {
		const SKDIROperand through = bto_build_expression(build, callee);
		const SKDType* const param = skd_slice_load(builder->module->named, through.word);
		const SKDIROperand* const args = build->values + start;
		SKDIRInst* const inst =
			skd_ir_build_template_call(builder, SKD_IR_TEMPLATE_NONE, param, args, count, types, results);
		return skd_ir_value(skd_ir_result(inst));
	} else if (skd_set_find(skd_pointer, &build->templates, target, &id)) {
		const SKDIROperand* const args = build->values + start;
		SKDUint32 arity = count;
		const SKDType* const instance = bto_build_instance(build, call, type, args, operands, &arity);
		SKDIRInst* const inst =
			skd_ir_build_template_call(builder, id, instance, operands, arity, types, results);
		return skd_ir_value(skd_ir_result(inst));
	}
	const SKDIROpcode opcode = bto_build_callee(build, call, &id);
	const SKDUint32 called = opcode == SKD_IR_CALL;
	const SKDIROperand* const args = build->values + start;
	SKDUint32 n_operands = count + called;
	operands[0] = skd_ir_literal(id);
	if (skd_ir_is_typed(opcode)) {
		const SKDType* const from = *skd_slice_data(skd_type_params(type));
		return skd_ir_build_cast(builder, opcode, result, args[0], from);
	} else if (skd_ir_is_masked(opcode)) {
		n_operands = bto_build_masked(build, call, type, args, count, operands);
	} else {
		skd_memory_copy(operands + called, args, sizeof(SKDIROperand) * count);
		if (!called) {
			bto_build_fold_const_args(build, call, type, operands);
		}
	}
	if (!called && results == 1) {
		return skd_ir_build_value(builder, opcode, result, operands, n_operands);
	}
	SKDIRInst* const inst = skd_ir_build(builder, opcode, operands, n_operands, types, results);
	return skd_ir_value(skd_ir_result(inst));
}

static SKDBool bto_build_is_choice(const BTOASTNode* node) {
	return node->kind == BTO_AST_CONDITIONAL && node->resolved->kind == SKD_TYPE_KIND_SIGNATURE;
}

static void bto_build_split_call(BTOBuild* build, BTOASTNode* call, BTOASTNode* node, SKDLength at,
                                 SKDLength start, const SKDIROperand* slots);

static void bto_build_arguments(BTOBuild* build, BTOASTNode* call, SKDLength at, SKDLength start,
                                const SKDIROperand* slots)
{
	for (; at < call->count && !bto_build_is_choice(bto_ast_child(call, at)); at++) {
		bto_build_item(build, bto_ast_child(call, at));
	}
	if (at < call->count) {
		bto_build_split_call(build, call, bto_ast_child(call, at), at, start, slots);
		return;
	}
	const SKDIROperand first = bto_build_call(build, call, start);
	for (SKDUint32 n = bto_build_results(call), i = 0; i < n; i++) {
		bto_build_store(build, slots[i], skd_ir_value(first.word + i));
	}
}

// c ? a : b -> t = alloca; if.thread c { store t, a } else { store t, b }; load t
static SKDIROperand bto_build_condition(BTOBuild* build, BTOASTNode* node) {
	const SKDIROperand value = bto_build_expression(build, node);
	return node->resolved == &SKD_TYPE_B32
		? value
		: skd_ir_build_convert(&build->builder, value, node->resolved, &SKD_TYPE_B32);
}

static void bto_build_terminate(BTOBuild* build, SKDIROpcode opcode) {
	if (!build->unreachable) {
		skd_ir_build_terminator(&build->builder, opcode, SKD_NULLPTR, 0);
	}
}

static void bto_build_split_call(BTOBuild* build, BTOASTNode* call, BTOASTNode* node, SKDLength at,
                                 SKDLength start, const SKDIROperand* slots)
{
	SKDIRBuilder* const builder = &build->builder;
	BTOASTNode* const* const parts = skd_slice_data(bto_ast_children(node));
	const SKDLength size = skd_vec_length(build->values);
	if (node->kind != BTO_AST_CONDITIONAL) {
		bto_build_push(build, bto_build_expression(build, node));
		bto_build_arguments(build, call, at + 1, start, slots);
		return;
	}
	const SKDIROperand condition = bto_build_condition(build, parts[0]);
	const SKDUint32 then = skd_ir_build_if(builder, condition, SKD_IR_SCOPE_THREAD);
	for (SKDUint32 i = 0; i < 2; i++) {
		skd_ir_block_begin(builder, then + i);
		bto_build_split_call(build, call, parts[1 + i], at, start, slots);
		skd_vec_resize(build->ctx, build->values, size);
		bto_build_terminate(build, SKD_IR_YIELD);
		skd_ir_block_end(builder);
	}
}

static SKDBool bto_build_has_choice_arg(const BTOASTNode* call) {
	for (SKDLength n = call->count, i = 1; i < n; i++) {
		if (bto_build_is_choice(bto_ast_child(call, i))) {
			return true;
		}
	}
	return false;
}

static SKDIROperand bto_build_call_expr(BTOBuild* build, BTOASTNode* call) {
	BTOASTNode* const callee = bto_ast_child(call, 0);
	const SKDType* const result = skd_type_result(callee->resolved);
	const SKDUint32 results = bto_build_results(call);
	const SKDLength start = skd_vec_length(build->values);
	SKDIROperand slots[SKD_IR_LIMIT];
	SKDIROperand value = SKD_IR_NONE;
	if (call->constant) {
		const SKDUint64* const values = skd_slice_data(call->constant->values);
		SKDLength at = 0;
		return skd_ir_build_folded(&build->builder, call->resolved, values, &at);
	} else if (callee->kind == BTO_AST_FIELD_EXPR) {
		const SKDType* const receiver = *skd_slice_data(skd_type_params(callee->resolved));
		BTOASTNode* const base = bto_ast_child(callee, 0);
		if (receiver->kind != SKD_TYPE_KIND_REFERENCE) {
			bto_build_push(build, bto_build_read(build, base));
		} else if (base->resolved->kind == SKD_TYPE_KIND_REFERENCE) {
			bto_build_push(build, bto_build_expression(build, base));
		} else {
			bto_build_push(build, bto_build_place(build, base));
		}
	}
	if (!bto_build_has_choice_arg(call)) {
		bto_build_items(build, bto_ast_children(call), 1);
		value = bto_build_call(build, call, start);
		skd_vec_resize(build->ctx, build->values, start);
		return value;
	}
	for (SKDUint32 i = 0; i < results; i++) {
		const SKDType* const type = result->kind == SKD_TYPE_KIND_TUPLE
			? skd_type_member(result, i)
			: result;
		const SKDType* const ref = bto_build_intern_reference(build, type, SKD_SPACE_THREAD);
		slots[i] = bto_build_value(build, SKD_IR_ALLOCA, ref, SKD_NULLPTR, 0);
	}
	bto_build_arguments(build, call, 1, start, slots);
	for (SKDUint32 i = 0; i < results; i++) {
		const SKDIROperand loaded = bto_build_load(build, slots[i]);
		if (i == 0) {
			value = loaded;
		}
	}
	skd_vec_resize(build->ctx, build->values, start);
	return value;
}

static void bto_build_unpack(BTOBuild* build, const SKDType* type, SKDIROperand value) {
	for (SKDLength n = skd_type_length(type), i = 0; i < n; i++) {
		bto_build_push(build, bto_build_element(build, type, skd_type_member(type, i), value, i));
	}
}

static void bto_build_item(BTOBuild* build, BTOASTNode* item) {
	BTOASTNode* const source = item->kind == BTO_AST_SPREAD ? bto_ast_child(item, 0) : item;
	if (item->kind == BTO_AST_KEY_VALUE) {
		const SKDIROperand value = bto_build_expression(build, bto_ast_child(item, 1));
		for (SKDLength n = bto_ast_ref(item)->index, i = 0; i < n; i++) {
			bto_build_push(build, value);
		}
	} else if (bto_ast_is_whole(item)) {
		bto_build_push(build, bto_build_expression(build, source));
	} else {
		bto_build_unpack(build, item->resolved, bto_build_expression(build, source));
	}
}

static void bto_build_returned(BTOBuild* build, BTOASTNode* node) {
	BTOASTNode* const sole = node->count == 1 ? bto_ast_child(node, 0) : SKD_NULLPTR;
	if (sole && sole->resolved->kind == SKD_TYPE_KIND_TUPLE) {
		bto_build_unpack(build, sole->resolved, bto_build_expression(build, sole));
		return;
	}
	bto_build_items(build, bto_ast_children(node), 0);
}

static void bto_build_flatten(BTOBuild* build, SKDLength start) {
	const SKDLength middle = skd_vec_length(build->values);
	for (SKDLength i = start; i < middle; i++) {
		const SKDIROperand value = build->values[i];
		const SKDType* const type = value.literal
			? SKD_NULLPTR
			: skd_ir_builder_value_type(&build->builder, value.word);
		if (type && type->kind == SKD_TYPE_KIND_VECTOR) {
			bto_build_unpack(build, type, value);
		} else {
			bto_build_push(build, value);
		}
	}
	const SKDLength count = skd_vec_length(build->values) - middle;
	for (SKDLength i = 0; i < count; i++) {
		build->values[start + i] = build->values[middle + i];
	}
	skd_vec_resize(build->ctx, build->values, start + count);
}

static SKDBool bto_build_has_columns(BTOBuild* build, const SKDType* type, SKDLength start) {
	const SKDLength rows = skd_type_rows(type);
	const SKDLength size = skd_vec_length(build->values);
	if (size - start != skd_type_cols(type)) {
		return false;
	}
	for (SKDLength i = start; i < size; i++) {
		const SKDIROperand value = build->values[i];
		if (value.literal) {
			return false;
		}
		const SKDType* const vector = skd_ir_builder_value_type(&build->builder, value.word);
		if (vector->kind != SKD_TYPE_KIND_VECTOR || skd_type_lanes(vector) != rows) {
			return false;
		}
	}
	return true;
}

static SKDIROperand bto_build_matrix(BTOBuild* build, const SKDType* type, SKDLength start) {
	const SKDLength rows = skd_type_rows(type);
	const SKDLength scalars = rows * skd_type_cols(type);
	if (bto_build_has_columns(build, type, start)) {
		return bto_build_construct(build, type, start);
	}
	bto_build_flatten(build, start);
	const SKDType* const column = skd_type_member(type, 0);
	for (SKDLength n = skd_type_cols(type), i = 0; i < n; i++) {
		const SKDIROperand* const lanes = build->values + start + i * rows;
		bto_build_push(build, bto_build_value(build, SKD_IR_CONSTRUCT, column, lanes, rows));
	}
	const SKDIROperand value = bto_build_construct(build, type, start + scalars);
	skd_vec_resize(build->ctx, build->values, start);
	return value;
}

static void bto_build_fill_value(BTOBuild* build, BTOBuildFill* fill, SKDIROperand part) {
	fill->value = bto_build_insert(build, fill->type, fill->value, part, fill->position++);
}

static void bto_build_fill_values(BTOBuild* build, BTOBuildFill* fill, SKDLength start) {
	for (SKDLength n = skd_vec_length(build->values), i = start; i < n; i++) {
		bto_build_fill_value(build, fill, build->values[i]);
	}
	skd_vec_resize(build->ctx, build->values, start);
}

static void bto_build_break_unless(BTOBuild* build, SKDIROperand go, SKDIRScope scope) {
	SKDIRBuilder* const builder = &build->builder;
	const SKDUint32 then = skd_ir_build_if(builder, go, scope);
	skd_ir_block_begin(builder, then);
	skd_ir_build_terminator(builder, SKD_IR_YIELD, SKD_NULLPTR, 0);
	skd_ir_block_end(builder);
	skd_ir_block_begin(builder, then + 1);
	skd_ir_build_terminator(builder, SKD_IR_BREAK, SKD_NULLPTR, 0);
	skd_ir_block_end(builder);
}

// ...src -> loop { r = phi(r0, r1); i = phi(0, i + 1); if i < n {} else break
//            r1 = insert(r, src[i], at + i); continue }, then phi(r)
static void bto_build_fill_loop(BTOBuild* build, BTOBuildFill* fill, SKDIROperand source,
                                const SKDType* source_type)
{
	SKDIRBuilder* const builder = &build->builder;
	const SKDLength length = skd_type_length(source_type);
	SKDIROperand heads[2] = { SKD_IR_NONE, SKD_IR_NONE };
	SKDIROperand initial[2][2] = { { fill->value, SKD_IR_NONE }, { SKD_IR_NONE, SKD_IR_NONE } };
	SKDIROperand next[2] = { SKD_IR_NONE, SKD_IR_NONE };
	const SKDType* const elem = skd_type_member(source_type, 0);
	const SKDType* const integer = &SKD_TYPE_I32;
	initial[1][0] = skd_ir_build_number(builder, integer, 0);
	const SKDIROperand one = skd_ir_build_number(builder, integer, 1);
	const SKDIROperand limit = skd_ir_build_number(builder, integer, (SKDSint64)length);
	const SKDIROperand offset = fill->position == 0
		? SKD_IR_NONE
		: skd_ir_build_number(builder, integer, (SKDSint64)fill->position);
	const SKDUint32 body = skd_ir_build_loop(builder, SKD_IR_SCOPE_DISPATCH);
	skd_ir_block_begin(builder, body);
	// Fill these in for now and patch them later in the body.
	heads[0] = bto_build_value(build, SKD_IR_PHI, fill->type, initial[0], 2);
	heads[1] = bto_build_value(build, SKD_IR_PHI, integer, initial[1], 2);
	const SKDType* const boolean = &SKD_TYPE_B32;
	const SKDIROperand more = bto_build_binary(build, SKD_IR_ILT, boolean, heads[1], limit);
	bto_build_break_unless(build, more, SKD_IR_SCOPE_DISPATCH);
	const SKDIROperand part = bto_build_binary(build, SKD_IR_EXTRACT, elem, source, heads[1]);
	const SKDIROperand position = skd_ir_is_none(offset)
		? heads[1]
		: bto_build_binary(build, SKD_IR_IADD, integer, heads[1], offset);
	const SKDIROperand operands[3] = { heads[0], part, position };
	next[0] = bto_build_value(build, SKD_IR_INSERT, fill->type, operands, 3);
	next[1] = bto_build_binary(build, SKD_IR_IADD, integer, heads[1], one);
	skd_ir_build_terminator(builder, SKD_IR_CONTINUE, SKD_NULLPTR, 0);
	skd_ir_block_end(builder);
	fill->value = bto_build_value(build, SKD_IR_PHI, fill->type, heads, 1);
	fill->position += length;
	for (SKDLength n = 2, i = 0; i < n; i++) {
		SKDIRInst* const phi = skd_ir_builder_def(builder, heads[i].word);
		skd_ir_store_operand(phi, 1, next[i]);
	}
}

static SKDIROperand bto_build_fill(BTOBuild* build, BTOASTNode* node) {
	const SKDIROperand undef = bto_build_value(build, SKD_IR_UNDEF, node->resolved, SKD_NULLPTR, 0);
	BTOBuildFill fill = { node->resolved, undef, 0 };
	for (SKDLength n = node->count, i = 0; i < n; i++) {
		BTOASTNode* const item = bto_ast_child(node, i);
		const SKDLength start = skd_vec_length(build->values);
		const SKDType* const type = item->resolved;
		if (item->kind == BTO_AST_SPREAD && skd_type_elem(type)
		 && skd_type_length(type) > BTO_BUILD_SPREAD_LIMIT)
		{
			bto_build_fill_loop(build, &fill, bto_build_expression(build, bto_ast_child(item, 0)), type);
			continue;
		}
		bto_build_item(build, item);
		bto_build_fill_values(build, &fill, start);
	}
	return fill.value;
}

static SKDIROperand bto_build_compound(BTOBuild* build, BTOASTNode* node) {
	const SKDType* const type = node->resolved;
	const SKDLength start = skd_vec_length(build->values);
	const SKDBool matrix = type->kind == SKD_TYPE_KIND_MATRIX;
	if (type->kind == SKD_TYPE_KIND_IMAGE) {
		const SKDIROperand texture = bto_build_expression(build, bto_ast_child(node, 0));
		const SKDIROperand parts[2] = {
			texture, bto_build_expression(build, bto_ast_child(node, 1))
		};
		return bto_build_value(build, SKD_IR_SAMPLED, type, parts, 2);
	} else if (!matrix && skd_type_length(type) > SKD_IR_LIMIT) {
		return bto_build_fill(build, node);
	}
	bto_build_items(build, bto_ast_children(node), 0);
	return matrix ? bto_build_matrix(build, type, start) : bto_build_construct(build, type, start);
}

static SKDIROperand bto_build_unary_expression(BTOBuild* build, BTOASTNode* node) {
	BTOASTNode* const operand = bto_ast_child(node, 0);
	const BTOTokenKind token = bto_ast_op(node);
	// Fold sign into literal to handle INT_MIN and correct rounding of floats.
	if (token == BTO_TOKEN_SUB
	 && (operand->kind == BTO_AST_LIT_INT || operand->kind == BTO_AST_LIT_FLOAT))
	{
		return bto_build_literal(build, operand, true);
	}
	const SKDIROperand value = bto_build_expression(build, operand);
	const SKDType* const type = operand->resolved;
	if ((token == BTO_TOKEN_ANY || token == BTO_TOKEN_ALL) && type->kind == SKD_TYPE_KIND_SCALAR) {
		return value;
	}
	return bto_build_operation(build, token, node->resolved, type, SKD_NULLPTR, value, SKD_IR_NONE);
}

static SKDIROperand bto_build_conditional(BTOBuild* build, BTOASTNode* node) {
	BTOASTNode* const* const parts = skd_slice_data(bto_ast_children(node));
	const SKDIROperand condition = bto_build_condition(build, parts[0]);
	if (condition.literal) {
		const SKDLength arm = skd_ir_literal_imm(&SKD_TYPE_B32, condition) ? 1 : 2;
		return bto_build_expression(build, parts[arm]);
	} else if (bto_ast_expr(node)->target == node) {
		const SKDIROperand yes = bto_build_expression(build, parts[1]);
		const SKDIROperand no = bto_build_expression(build, parts[2]);
		const SKDIROperand operands[3] = { condition, yes, no };
		return bto_build_value(build, SKD_IR_SELECT, node->resolved, operands, 3);
	}
	SKDIRBuilder* const builder = &build->builder;
	const SKDType* const ref = bto_build_intern_reference(build, node->resolved, SKD_SPACE_THREAD);
	const SKDIROperand slot = bto_build_value(build, SKD_IR_ALLOCA, ref, SKD_NULLPTR, 0);
	const SKDUint32 then = skd_ir_build_if(builder, condition, SKD_IR_SCOPE_THREAD);
	for (SKDUint32 i = 0; i < 2; i++) {
		skd_ir_block_begin(builder, then + i);
		bto_build_store(build, slot, bto_build_expression(build, parts[1 + i]));
		bto_build_terminate(build, SKD_IR_YIELD);
		skd_ir_block_end(builder);
	}
	return bto_build_load(build, slot);
}

static SKDIROperand bto_build_binary_expression(BTOBuild* build, BTOASTNode* node) {
	BTOASTNode* const left = bto_ast_child(node, 0);
	BTOASTNode* const right = bto_ast_child(node, 1);
	const SKDIROperand lhs = bto_build_expression(build, left);
	if (node->op == BTO_TOKEN_POW) {
		const SKDUint32 power = (SKDUint32)*skd_slice_data(right->constant->values);
		const SKDIROperand exponent = skd_ir_literal(power);
		const SKDScalarKind kind = skd_type_scalar_of(node->resolved).kind;
		const SKDIROpcode opcode = skd_ir_pick(SKD_OPERATOR_POW, kind, 2);
		return bto_build_binary(build, opcode, node->resolved, lhs, exponent);
	}
	const SKDIROperand rhs = bto_build_expression(build, right);
	const BTOTokenKind op = bto_ast_op(node);
	return bto_build_operation(build, op, node->resolved, left->resolved, right->resolved, lhs, rhs);
}

static SKDIROperand bto_build_pack(BTOBuild* build, const BTOASTNode* node) {
	SKDIRBuilder* const builder = &build->builder;
	const SKDType* const type = node->resolved;
	const SKDType* const lane = skd_type_scalar_part(type);
	const SKDLength start = skd_vec_length(build->values);
	SKDUint64 known[4] = { 0, 0, 0, 0 };
	SKDLength at = 0;
	for (SKDLength n = node->count, i = 0; i < n; i++) {
		const BTOASTNode* const field = bto_ast_child(node, i);
		BTOASTNode* const value = bto_ast_child(field, 0);
		SKDIROperand part = SKD_IR_NONE;
		if (value->kind != BTO_AST_PLACEHOLDER) {
			part = bto_build_expression(build, value);
		}
		if (part.literal) {
			const SKDUint64 bits = skd_ir_literal_imm(value->resolved, part) & bto_ast_bit_mask(field);
			known[0] |= bits << bto_ast_ref(field)->index;
		}
		skd_vec_push(build->ctx, build->values, part);
	}
	for (SKDUint32 n_lanes = skd_type_lanes(type), k = 0; k < n_lanes; k++) {
		known[k] = skd_const_normalize(type, known[0]);
	}
	SKDIROperand packed = skd_ir_build_folded(builder, type, known, &at);
	for (SKDLength n = node->count, i = 0; i < n; i++) {
		const BTOASTNode* const field = bto_ast_child(node, i);
		const SKDIROperand part = build->values[start + i];
		if (skd_ir_is_none(part) || part.literal) {
			continue;
		}
		const SKDIROperand operands[4] = {
			packed, part, skd_ir_build_literal(builder, lane, bto_ast_ref(field)->index),
			skd_ir_build_literal(builder, lane, bto_ast_bit_width(field))
		};
		packed = bto_build_value(build, SKD_IR_BFI, type, operands, 4);
	}
	skd_vec_resize(build->ctx, build->values, start);
	return packed;
}

static SKDIROperand bto_build_cast(BTOBuild* build, BTOASTNode* node) {
	BTOASTNode* const operand = bto_ast_child(node, 0);
	const SKDIROperand value = bto_build_expression(build, operand);
	return skd_ir_build_convert(&build->builder, value, operand->resolved, node->resolved);
}

static SKDIROperand bto_build_expression(BTOBuild* build, BTOASTNode* node) {
	if (node->constant && node->kind != BTO_AST_IDENT) {
		const SKDUint64* const values = skd_slice_data(node->constant->values);
		SKDLength at = 0;
		return skd_ir_build_folded(&build->builder, node->resolved, values, &at);
	}
	switch (node->kind) {
	case BTO_AST_IDENT:       return bto_build_ident(build, node);
	case BTO_AST_SELECTOR:    return bto_build_enumerator(build, node);
	case BTO_AST_CALL:        return bto_build_call_expr(build, node);
	case BTO_AST_INSTANCE:    return bto_build_name(build, bto_build_function_type(build, node));
	case BTO_AST_COMPOUND:    return bto_build_compound(build, node);
	case BTO_AST_PACK:        return bto_build_pack(build, node);
	case BTO_AST_UNARY:       return bto_build_unary_expression(build, node);
	case BTO_AST_BINARY:      return bto_build_binary_expression(build, node);
	case BTO_AST_CONDITIONAL: return bto_build_conditional(build, node);
	case BTO_AST_CAST:        return bto_build_cast(build, node);
	case BTO_AST_REF:         return bto_build_place(build, bto_ast_child(node, 0));
	case BTO_AST_DEREF:       return bto_build_load(build, bto_build_place(build, node));
	case BTO_AST_SPREAD: {
		const SKDLength start = skd_vec_length(build->values);
		bto_build_item(build, node);
		const SKDIROperand value = build->values[start];
		skd_vec_resize(build->ctx, build->values, start);
		return value;
	}
	case BTO_AST_LIT_INT: case BTO_AST_LIT_FLOAT: case BTO_AST_LIT_BOOL:
		return bto_build_literal(build, node, false);
	default:
		if (bto_build_is_texel(node) || bto_build_is_sample(node)) {
			return bto_build_texel(build, node, SKD_IR_NONE);
		} else if (bto_build_addressed(build, node)) {
			return bto_build_load(build, bto_build_place(build, node));
		}
		return bto_build_member(build, node);
	}
}

// v.zx = w -> v = insert(insert(v, w.x, 2), w.y, 0)
static SKDIROperand bto_build_swizzle_store(BTOBuild* build, const BTOASTNode* node,
                                            SKDIROperand vector, SKDIROperand value)
{
	const SKDString name = bto_ast_ref(node)->name;
	const SKDType* const type = skd_type_nonref(bto_ast_child(node, 0)->resolved);
	SKDIROperand current = vector;
	if (skd_string_length(name) == 1) {
		return bto_build_insert(build, type, vector, value, skd_char_lane(*skd_slice_data(name)) & 3);
	}
	const SKDType* const scalar = skd_type_scalar_part(type);
	for (SKDLength n = skd_string_length(name), i = 0; i < n; i++) {
		const SKDIROperand part = bto_build_extract(build, scalar, value, i);
		const SKDUint32 lane = skd_char_lane(skd_slice_load(name, i)) & 3;
		current = bto_build_insert(build, type, current, part, lane);
	}
	return current;
}

static void bto_build_store_place(BTOBuild* build, BTOASTNode* target, SKDIROperand value) {
	if (bto_build_is_texel(target) || bto_build_is_sample(target)) {
		bto_build_texel(build, target, value);
	} else if (bto_build_addressed(build, target) || target->kind == BTO_AST_IDENT) {
		bto_build_store(build, bto_build_place(build, target), value);
	} else {
		// a[i] = v -> a = insert(a, v, i), and so on out to the slot
		BTOASTNode* const base = bto_ast_child(target, 0);
		const SKDType* const type = skd_type_nonref(base->resolved);
		const SKDBool field = target->kind == BTO_AST_FIELD_EXPR;
		const SKDIROperand aggregate = bto_build_read(build, base);
		SKDIROperand operands[3] = { aggregate, value, SKD_IR_NONE };
		const SKDIROperand updated = field && type->kind != SKD_TYPE_KIND_STRUCT
			? bto_build_swizzle_store(build, target, aggregate, value)
			: bto_build_keyed(build, SKD_IR_INSERT, type, target, operands, 2);
		bto_build_store_place(build, base, updated);
	}
}

static SKDIROperand bto_build_assigned(BTOBuild* build, const BTOASTNode* node, const SKDType* type,
                                       SKDIROperand current)
{
	BTOASTNode* const source = bto_ast_child(node, 1);
	const BTOTokenKind operation = bto_ast_op(node);
	if (operation == BTO_TOKEN_POW) {
		const SKDUint32 power = (SKDUint32)*skd_slice_data(source->constant->values);
		const SKDIROpcode opcode = skd_ir_pick(SKD_OPERATOR_POW, skd_type_scalar_of(type).kind, 2);
		return bto_build_binary(build, opcode, type, current, skd_ir_literal(power));
	}
	const SKDIROperand rhs = bto_build_expression(build, source);
	return operation == BTO_TOKEN_ASSIGN
		? rhs
		: bto_build_operation(build, operation, type, type, source->resolved, current, rhs);
}

static void bto_build_assign(BTOBuild* build, BTOASTNode* node) {
	BTOASTNode* const target = bto_ast_child(node, 0);
	if (bto_ast_op(node) == BTO_TOKEN_ASSIGN) {
		bto_build_store_place(build, target, bto_build_expression(build, bto_ast_child(node, 1)));
		return;
	}
	// a op= b -> a = a op b, with the indices and coordinates of a built once
	build->memoizing = true;
	const SKDIROperand current = bto_build_expression(build, target);
	build->memoizing = false;
	bto_build_store_place(build, target, bto_build_assigned(build, node, target->resolved, current));
	skd_map_clear(&build->keys);
}

static SKDIROperand bto_build_bits(BTOBuild* build, const BTOASTNode* field, SKDIROperand from) {
	SKDIRBuilder* const builder = &build->builder;
	const SKDType* const type = bto_ast_child(field, 0)->resolved;
	const SKDType* const lane = skd_type_scalar_part(type);
	const SKDUint32 offset = bto_ast_ref(field)->index;
	const SKDUint64 mask = bto_ast_bit_mask(field);
	const SKDBool sign = skd_type_scalar_of(type).kind == SKD_SCALAR_KIND_SINT;
	if (from.literal) {
		const SKDUint64 bits = (skd_ir_literal_imm(type, from) >> offset) & mask;
		const SKDUint64 top = sign ? mask ^ (mask >> 1) : 0;
		return skd_ir_build_literal(builder, type, skd_const_normalize(type, (bits ^ top) - top));
	}
	const SKDIROperand operands[3] = {
		from, skd_ir_build_literal(builder, lane, offset),
		skd_ir_build_literal(builder, lane, bto_ast_bit_width(field))
	};
	return bto_build_value(build, sign ? SKD_IR_IBFE : SKD_IR_UBFE, type, operands, 3);
}

static SKDIROperand bto_build_pattern_part(BTOBuild* build, const BTOASTNode* pattern,
                                           SKDIROperand from, SKDLength idx)
{
	const BTOASTNode* const item = bto_ast_child(pattern, idx);
	const SKDType* const have = pattern->resolved;
	if (pattern->op == BTO_TOKEN_LT) {
		return bto_build_bits(build, item, from);
	} else if (pattern->op == BTO_TOKEN_LPAREN && have->kind != SKD_TYPE_KIND_TUPLE) {
		return from;
	}
	return bto_build_element(build, have, item->resolved, from, idx);
}

static void bto_build_destructure(BTOBuild* build, const BTOASTNode* binding, SKDIROperand value) {
	if (binding->kind != BTO_AST_PATTERN) {
		bto_build_bind(build, binding, value);
		return;
	}
	for (SKDLength n = bto_ast_count_pattern(binding), i = 0; i < n; i++) {
		const BTOASTNode* const item = bto_ast_child(binding, i);
		const BTOASTNode* const target = item->kind == BTO_AST_BIT_FIELD
			? bto_ast_child(item, 0)
			: item;
		if (!bto_ast_is_placeholder(target)) {
			bto_build_destructure(build, target, bto_build_pattern_part(build, binding, value, i));
		}
	}
}

static void bto_build_let(BTOBuild* build, BTOASTNode* node) {
	BTOASTNode* const binding = bto_ast_child(node, 0);
	if (node->count == 1 && bto_ast_declared(binding, SKD_STRING("workgroup"))) {
		const SKDIROperand pointer = bto_build_address(build, binding, SKD_SPACE_WORKGROUP);
		bto_build_declare(build, binding, pointer, BTO_BUILD_LOCAL_MEMORY);
		return;
	} else if (node->count == 1) {
		bto_build_declare_slot(build, binding, SKD_NULLPTR);
		return;
	}
	const SKDIROperand value = bto_build_expression(build, bto_ast_child(node, 1));
	if (!bto_ast_is_placeholder(binding)) {
		bto_build_destructure(build, binding, value);
	}
	if (node->op == BTO_TOKEN_WITH) {
		bto_build_with(build, binding);
	}
}

static void bto_build_statements(BTOBuild* build, BTOASTNodes stmts) {
	bto_build_enter(build);
	for (SKDLength n = skd_slice_length(stmts), i = 0; i < n; i++) {
		if (build->unreachable) {
			break;
		}
		bto_build_statement(build, skd_slice_load(stmts, i));
	}
	bto_build_leave(build);
}

static void bto_build_if(BTOBuild* build, BTOASTNode* node) {
	SKDIRBuilder* const builder = &build->builder;
	const SKDLength branches = skd_vec_length(build->branches);
	BTOASTNode* arm = node;
	// if a {} else if b {} else {} -> if a {} else { if b {} else {} }
	while (arm && arm->kind == BTO_AST_IF) {
		BTOASTNode* const init = bto_ast_child(arm, 0);
		if (init) {
			bto_build_statement(build, init);
		}
		const SKDIROperand cond = bto_build_condition(build, bto_ast_child(arm, 1));
		if (cond.literal && skd_ir_literal_imm(&SKD_TYPE_B32, cond) != 0) {
			bto_build_statements(build, bto_ast_children(bto_ast_child(arm, 2)));
			arm = SKD_NULLPTR;
			break;
		} else if (cond.literal) {
			arm = bto_ast_child(arm, 3);
			continue;
		}
		const SKDUint32 then = skd_ir_build_if(builder, cond, (SKDIRScope)bto_ast_scope(arm));
		skd_ir_block_begin(builder, then);
		bto_build_statements(build, bto_ast_children(bto_ast_child(arm, 2)));
		bto_build_terminate(build, SKD_IR_YIELD);
		skd_ir_block_end(builder);
		const SKDBool then_unreachable = build->unreachable;
		build->unreachable = false;
		arm = bto_ast_child(arm, 3);
		if (arm) {
			skd_vec_push(build->ctx, build->branches, then_unreachable);
			skd_ir_block_begin(builder, then + 1);
		}
	}
	if (arm) {
		bto_build_statements(build, bto_ast_children(arm));
	}
	while (skd_vec_length(build->branches) > branches) {
		const SKDBool then_unreachable = skd_vec_pop(build->branches);
		bto_build_terminate(build, SKD_IR_YIELD);
		skd_ir_block_end(builder);
		// Code after an if is only dead when the else and every other arm end in a jump.
		build->unreachable = build->unreachable && then_unreachable;
	}
}

// A const if decided per instance has both arms, and the instance takes one.
static void bto_build_if_const(BTOBuild* build, const BTOASTNode* node) {
	SKDIRBuilder* const builder = &build->builder;
	BTOASTNode* const other = bto_ast_child(node, 2);
	const SKDIROperand cond = bto_build_condition(build, bto_ast_child(node, 0));
	const SKDUint32 then = skd_ir_build_if_const(builder, cond);
	skd_ir_block_begin(builder, then);
	bto_build_statements(build, bto_ast_children(bto_ast_child(node, 1)));
	bto_build_terminate(build, SKD_IR_YIELD);
	skd_ir_block_end(builder);
	const SKDBool then_unreachable = build->unreachable;
	build->unreachable = false;
	if (!other) {
		return;
	}
	skd_ir_block_begin(builder, then + 1);
	if (other->kind == BTO_AST_CONST_IF) {
		bto_build_statement(build, other);
	} else {
		bto_build_statements(build, bto_ast_children(other));
	}
	bto_build_terminate(build, SKD_IR_YIELD);
	skd_ir_block_end(builder);
	build->unreachable = build->unreachable && then_unreachable;
}

static SKDBool bto_build_next_run(const BTOASTNode* source, SKDLength* at, BTOBuildRun* run) {
	if (source->kind == BTO_AST_RANGE) {
		const SKDUint64 high = *skd_slice_data(bto_ast_child(source, 1)->constant->values);
		run->low = *skd_slice_data(bto_ast_child(source, 0)->constant->values);
		run->high = high - (source->op == BTO_TOKEN_XRANGE);
		run->position = 0;
		*at += 1;
		return *at == 1;
	}
	const SKDType* const keys = source->resolved;
	if (keys->kind == SKD_TYPE_KIND_DOMAIN) {
		const SKDRanges ranges = keys->as.domain.ranges;
		if (*at == skd_slice_length(ranges)) {
			return false;
		}
		const SKDRange range = skd_slice_load(ranges, *at);
		run->low = range.low;
		run->high = range.high;
		run->position = keys->as.domain.positions[(*at)++];
		return true;
	}
	const SKDType* const underlying = skd_type_underlying(keys);
	const SKDEnums enums = keys->as.enumeration.enums;
	const SKDLength count = skd_slice_length(enums);
	if (*at == count) {
		return false;
	}
	SKDLength end = *at + 1;
	for (; end < count; end++) {
		const SKDUint64 value = (SKDUint64)skd_slice_addr(enums, end)->value;
		if (value - (SKDUint64)skd_slice_addr(enums, end - 1)->value != 1) {
			break;
		}
	}
	run->low = skd_const_number(underlying, skd_slice_addr(enums, *at)->value);
	run->high = skd_const_number(underlying, skd_slice_addr(enums, end - 1)->value);
	run->position = *at;
	*at = end;
	return true;
}

static SKDIROperand bto_build_count(BTOBuild* build, SKDArg count) {
	return skd_arg_known(count)
		? skd_ir_build_number(&build->builder, &SKD_TYPE_U32, (SKDSint64)skd_arg_count(count))
		: skd_ir_value((SKDIRValue)(count.type->as.param.index - build->first) + 1);
}

static SKDUint64 bto_build_count_keys(const BTOASTNode* source) {
	SKDUint64 n_keys = 0;
	SKDLength at = 0;
	for (BTOBuildRun run; bto_build_next_run(source, &at, &run);) {
		n_keys = run.position + (run.high - run.low) + 1;
	}
	return n_keys;
}

static SKDIROperand bto_build_position_key(BTOBuild* build, const BTOASTNode* node, SKDIROperand k)
{
	SKDIRBuilder* const builder = &build->builder;
	const BTOASTNode* const source = bto_ast_child(node, 1);
	const SKDType* const keys = bto_ast_child(node, 0)->resolved;
	const SKDType* const underlying = skd_type_underlying(keys);
	const SKDType* const u32 = &SKD_TYPE_U32;
	const SKDIROpcode at_least = skd_ir_pick(SKD_OPERATOR_GEQ, SKD_SCALAR_KIND_UINT, 2);
	const SKDIROperand position = skd_type_is_float(underlying)
		? SKD_IR_NONE
		: skd_ir_build_convert(builder, k, u32, underlying);
	SKDIROperand key = SKD_IR_NONE;
	SKDLength at = 0;
	for (BTOBuildRun run; bto_build_next_run(source, &at, &run);) {
		const SKDSint64 offset = (SKDSint64)(run.low - run.position);
		SKDIROperand value = skd_ir_build_literal(builder, underlying, run.low);
		if (run.low != run.high) {
			const SKDIROperand base = skd_ir_build_number(builder, underlying, offset);
			value = bto_build_binary(build, SKD_IR_IADD, underlying, position, base);
		}
		if (skd_ir_is_none(key)) {
			key = value;
			continue;
		}
		const SKDIROperand first = skd_ir_build_number(builder, u32, (SKDSint64)run.position);
		const SKDIROperand after = bto_build_binary(build, at_least, &SKD_TYPE_B32, k, first);
		const SKDIROperand operands[3] = { after, value, key };
		key = bto_build_value(build, SKD_IR_SELECT, underlying, operands, 3);
	}
	return skd_ir_build_convert(builder, key, underlying, keys);
}

static void bto_build_for_in_step(BTOBuild* build, const BTOBuildLoop* loop) {
	SKDIRBuilder* const builder = &build->builder;
	const BTOASTNode* const source = bto_ast_child(loop->for_in, 1);
	const SKDIROperand at = bto_build_load(build, loop->cursor);
	if (!bto_ast_is_for_in_keys(loop->for_in)) {
		const SKDIROperand one = skd_ir_build_number(builder, &SKD_TYPE_U32, 1);
		const SKDIROperand next = bto_build_binary(build, SKD_IR_IADD, &SKD_TYPE_U32, at, one);
		bto_build_store(build, loop->cursor, next);
		return;
	}
	const SKDType* const underlying = skd_type_underlying(bto_ast_child(loop->for_in, 0)->resolved);
	const SKDScalarKind kind = skd_type_scalar_of(underlying).kind;
	const SKDType* const boolean = &SKD_TYPE_B32;
	const SKDIRScope scope = (SKDIRScope)bto_ast_scope(loop->for_in);
	const SKDIROpcode equal = skd_ir_pick(SKD_OPERATOR_EQ, kind, 2);
	const SKDIROpcode differs = skd_ir_pick(SKD_OPERATOR_NE, kind, 2);
	BTOBuildRun last = { 0, 0, 0 };
	SKDBool long_runs = false;
	SKDLength index = 0;
	for (BTOBuildRun run; bto_build_next_run(source, &index, &run); last = run) {
		long_runs = long_runs || run.low != run.high;
	}
	const SKDIROperand high = skd_ir_build_literal(builder, underlying, last.high);
	const SKDIROperand one = skd_ir_build_number(builder, underlying, 1);
	SKDIROperand next = skd_ir_build_literal(builder, underlying, last.low);
	if (long_runs) {
		next = bto_build_binary(build, SKD_IR_IADD, underlying, at, one);
	}
	bto_build_break_unless(build, bto_build_binary(build, differs, boolean, at, high), scope);
	index = 0;
	BTOBuildRun before = { 0, 0, 0 };
	for (BTOBuildRun run; bto_build_next_run(source, &index, &run); before = run) {
		if (run.position == 0) {
			continue;
		}
		const SKDIROperand end = skd_ir_build_literal(builder, underlying, before.high);
		const SKDIROperand ended = bto_build_binary(build, equal, boolean, at, end);
		const SKDIROperand low = skd_ir_build_literal(builder, underlying, run.low);
		const SKDIROperand operands[3] = { ended, low, next };
		next = bto_build_value(build, SKD_IR_SELECT, underlying, operands, 3);
	}
	bto_build_store(build, loop->cursor, next);
}

static SKDIROperand bto_build_for_in_element(BTOBuild* build, const BTOASTNode* node,
                                             SKDIROperand from, SKDIROperand k)
{
	const SKDType* const source = bto_ast_child(node, 1)->resolved;
	const SKDIROpcode opcode = source->kind == SKD_TYPE_KIND_REFERENCE
		? SKD_IR_ACCESS
		: SKD_IR_EXTRACT;
	return bto_build_binary(build, opcode, bto_ast_child(node, 0)->resolved, from, k);
}

static void bto_build_continue(BTOBuild* build) {
	const BTOBuildLoop loop = skd_vec_last(build->loops);
	if (loop.for_in) {
		bto_build_for_in_step(build, &loop);
	} else if (loop.step) {
		bto_build_statement(build, loop.step);
	}
	bto_build_jump(build, SKD_IR_CONTINUE, skd_vec_length(build->values));
}

static void bto_build_for_in(BTOBuild* build, BTOASTNode* node) {
	SKDIRBuilder* const builder = &build->builder;
	BTOASTNode* const source = bto_ast_child(node, 1);
	const SKDType* const type = bto_ast_child(node, 0)->resolved;
	const SKDIRScope scope = (SKDIRScope)bto_ast_scope(node);
	const SKDBool over_keys = bto_ast_is_for_in_keys(node);
	const SKDType* cursor = &SKD_TYPE_U32;
	SKDIROperand from = SKD_IR_NONE;
	SKDIROperand value = SKD_IR_NONE;
	BTOBuildRun first = { 0, 0, 0 };
	SKDLength index = 0;
	if (!over_keys) {
		from = bto_build_expression(build, source);
	} else if (bto_build_next_run(source, &index, &first)) {
		cursor = skd_type_underlying(type);
	} else {
		return;
	}
	const SKDType* const ref = bto_build_intern_reference(build, cursor, SKD_SPACE_THREAD);
	const SKDIROperand slot = bto_build_value(build, SKD_IR_ALLOCA, ref, SKD_NULLPTR, 0);
	const BTOBuildLoop loop = { SKD_NULLPTR, true, node, slot };
	bto_build_store(build, slot, skd_ir_build_literal(builder, cursor, first.low));
	const SKDUint32 body = skd_ir_build_loop(builder, scope);
	skd_vec_push(build->ctx, build->loops, loop);
	skd_ir_block_begin(builder, body);
	const SKDIROperand at = bto_build_load(build, slot);
	if (over_keys) {
		value = skd_ir_build_convert(builder, at, cursor, type);
	} else {
		const SKDIROpcode below = skd_ir_pick(SKD_OPERATOR_LT, SKD_SCALAR_KIND_UINT, 2);
		const SKDType* const sequence = skd_type_nonref(source->resolved);
		const SKDIROperand count = bto_build_count(build, *skd_slice_data(sequence->args));
		bto_build_break_unless(build, bto_build_binary(build, below, &SKD_TYPE_B32, at, count), scope);
		value = bto_build_for_in_element(build, node, from, at);
	}
	bto_build_bind(build, bto_ast_child(node, 0), value);
	bto_build_statements(build, bto_ast_children(bto_ast_child(node, 3)));
	if (!build->unreachable) {
		bto_build_continue(build);
	}
	skd_ir_block_end(builder);
	skd_vec_resize(build->ctx, build->loops, skd_vec_length(build->loops) - 1);
	build->unreachable = false;
}

static void bto_build_const_for_in(BTOBuild* build, const BTOASTNode* node) {
	SKDIRBuilder* const builder = &build->builder;
	BTOASTNode* const source = bto_ast_child(node, 1);
	const BTOASTNode* const var = bto_ast_stmt(node)->target;
	const SKDBool over_keys = bto_ast_is_for_in_keys(node);
	const SKDType* const u32 = &SKD_TYPE_U32;
	const SKDIROperand start = skd_ir_build_number(builder, u32, 0);
	SKDIROperand from = SKD_IR_NONE;
	SKDIROperand count = SKD_IR_NONE;
	if (over_keys) {
		const SKDUint64 n_keys = bto_build_count_keys(source);
		if (n_keys == 0) {
			return;
		}
		count = skd_ir_build_number(builder, u32, (SKDSint64)n_keys);
	} else {
		const SKDType* const sequence = skd_type_nonref(source->resolved);
		from = bto_build_expression(build, source);
		count = bto_build_count(build, *skd_slice_data(sequence->args));
	}
	const SKDUint32 body = skd_ir_build_loop_const(builder);
	skd_ir_block_begin(builder, body);
	const SKDIROperand iv = bto_build_value(build, SKD_IR_IV_CONST, u32, &start, 1);
	const SKDIROpcode below = skd_ir_pick(SKD_OPERATOR_LT, SKD_SCALAR_KIND_UINT, 2);
	const SKDIROperand in_range = bto_build_binary(build, below, &SKD_TYPE_B32, iv, count);
	const SKDUint32 then = skd_ir_build_if_const(builder, in_range);
	skd_ir_block_begin(builder, then);
	if (over_keys) {
		bto_build_declare(build, var, bto_build_position_key(build, node, iv), BTO_BUILD_LOCAL_VALUE);
	} else {
		bto_build_bind(build, var, bto_build_for_in_element(build, node, from, iv));
	}
	bto_build_statements(build, bto_ast_children(bto_ast_child(node, 3)));
	if (!build->unreachable) {
		const SKDIROperand one = skd_ir_build_number(builder, u32, 1);
		const SKDIROperand latch[2] = { iv, bto_build_binary(build, SKD_IR_IADD, u32, iv, one) };
		skd_ir_build(builder, SKD_IR_LATCH_CONST, latch, 2, SKD_NULLPTR, 0);
	}
	bto_build_terminate(build, SKD_IR_YIELD);
	skd_ir_block_end(builder);
	build->unreachable = false;
	bto_build_terminate(build, SKD_IR_YIELD);
	skd_ir_block_end(builder);
}

// for i; c; s { b } -> i; loop { if c {} else { break } b; s; continue }
static void bto_build_for(BTOBuild* build, BTOASTNode* node) {
	if (bto_ast_is_for_in(node)) {
		bto_build_for_in(build, node);
		return;
	}
	BTOASTNode* const init = bto_ast_child(node, 0);
	BTOASTNode* const cond = bto_ast_child(node, 1);
	SKDIRBuilder* const builder = &build->builder;
	BTOBuildLoop loop = { bto_ast_child(node, 2), !bto_ast_endless(node), SKD_NULLPTR, SKD_IR_NONE };
	if (init) {
		bto_build_statement(build, init);
	}
	const SKDIRScope scope = (SKDIRScope)bto_ast_scope(node);
	const SKDUint32 body = skd_ir_build_loop(builder, scope);
	skd_vec_push(build->ctx, build->loops, loop);
	skd_ir_block_begin(builder, body);
	if (loop.breaks) {
		bto_build_break_unless(build, bto_build_condition(build, cond), scope);
	}
	bto_build_statements(build, bto_ast_children(bto_ast_child(node, 3)));
	if (!build->unreachable) {
		bto_build_continue(build);
	}
	skd_ir_block_end(builder);
	loop = skd_vec_pop(build->loops);
	// With no condition and no break there is no way out of the loop.
	build->unreachable = !loop.breaks;
}

static void bto_build_const_for(BTOBuild* build, const BTOASTNode* node) {
	SKDIRBuilder* const builder = &build->builder;
	if (bto_ast_is_for_in(node)) {
		bto_build_const_for_in(build, node);
		return;
	}
	const BTOASTNode* const var = bto_ast_stmt(node)->target;
	const SKDIROperand start =
		bto_build_expression(build, bto_ast_child(bto_ast_child(node, 0), 1));
	const SKDUint32 body = skd_ir_build_loop_const(builder);
	skd_ir_block_begin(builder, body);
	const SKDIROperand iv = bto_build_value(build, SKD_IR_IV_CONST, var->resolved, &start, 1);
	bto_build_declare(build, var, iv, BTO_BUILD_LOCAL_VALUE);
	const SKDIROperand more = bto_build_condition(build, bto_ast_child(node, 1));
	const SKDUint32 then = skd_ir_build_if_const(builder, more);
	skd_ir_block_begin(builder, then);
	bto_build_statements(build, bto_ast_children(bto_ast_child(node, 3)));
	if (!build->unreachable) {
		const SKDIROperand next = bto_build_assigned(build, bto_ast_child(node, 2), var->resolved, iv);
		const SKDIROperand latch[2] = { iv, next };
		skd_ir_build(builder, SKD_IR_LATCH_CONST, latch, 2, SKD_NULLPTR, 0);
	}
	bto_build_terminate(build, SKD_IR_YIELD);
	skd_ir_block_end(builder);
	build->unreachable = false;
	bto_build_terminate(build, SKD_IR_YIELD);
	skd_ir_block_end(builder);
}

static SKDUint32 bto_build_attribute_number(const BTOASTNode* attr, SKDLength index) {
	const BTOASTNode* from = SKD_NULLPTR;
	SKDUint64 value = 0;
	bto_ast_find_arg_value(attr, 0, index, &from, &value);
	return (SKDUint32)value;
}

static void bto_build_block(BTOBuild* build, const BTOASTNode* node) {
	SKDIRBuilder* const builder = &build->builder;
	const SKDUint8 outer = skd_ir_builder_current(builder)->fast;
	skd_ir_build_branch(builder, bto_ast_math(node, outer));
	bto_build_statements(build, bto_ast_children(node));
	if (!build->unreachable) {
		skd_ir_build_branch(builder, outer);
	}
}

static void bto_build_statement(BTOBuild* build, BTOASTNode* node) {
	SKDIRBuilder* const builder = &build->builder;
	const SKDLength start = skd_vec_length(build->values);
	const BTOASTNode* arm = SKD_NULLPTR;
	skd_ir_builder_locate(builder, node->location[0]);
	switch (node->kind) {
	case BTO_AST_BLOCK:     bto_build_block(build, node); break;
	case BTO_AST_LET:       bto_build_let(build, node); break;
	case BTO_AST_ASSIGN:    bto_build_assign(build, node); break;
	case BTO_AST_EXPR_STMT: bto_build_expression(build, bto_ast_child(node, 0)); break;
	case BTO_AST_KILL:      bto_build_jump(build, SKD_IR_KILL, start); break;
	case BTO_AST_CONTINUE:  bto_build_continue(build); break;
	case BTO_AST_IF:        bto_build_if(build, node); break;
	case BTO_AST_FOR:       bto_build_for(build, node); break;
	case BTO_AST_CONST_FOR: bto_build_const_for(build, node); break;
	case BTO_AST_RETURN:
		bto_build_returned(build, node);
		bto_build_jump(build, SKD_IR_RETURN, start);
		break;
	case BTO_AST_DEMOTE:
		skd_ir_build(builder, SKD_IR_DEMOTE, SKD_NULLPTR, 0, SKD_NULLPTR, 0);
		break;
	case BTO_AST_BREAK:
		skd_vec_last(build->loops).breaks = true;
		bto_build_jump(build, SKD_IR_BREAK, start);
		break;
	case BTO_AST_CONST_IF:
		arm = bto_ast_chosen(node);
		if (arm && arm->kind == BTO_AST_CONST_IF) {
			bto_build_if_const(build, arm);
		} else if (arm) {
			bto_build_statements(build, bto_ast_children(arm));
		}
		break;
	case BTO_AST_CONST:
		if (bto_ast_per_instance(node)) {
			BTOASTNode* const value = bto_ast_child(node, 0);
			const SKDIROperand operand = bto_build_expression(build, value);
			const SKDIROperand constant =
				skd_ir_build_convert(builder, operand, value->resolved, node->resolved);
			bto_build_declare(build, node, constant, BTO_BUILD_LOCAL_VALUE);
		}
		break;
	}
}

static SKDIRBinding bto_build_binding(const BTOASTNode* node) {
	const BTOASTNode* const interpolate = bto_ast_attribute(node, SKD_STRING("interpolate"));
	const SKDType* const type = node->resolved;
	SKDIRBinding binding;
	skd_memory_fill(&binding, 0, sizeof binding);
	for skd_slice_each(BTOASTNode* const, elem, bto_ast_attrs(node)) {
		const BTOASTNode* const attr = *elem;
		SKDIRBind kind = SKD_IR_BIND_NONE;
		SKDIRBuiltin builtin = SKD_IR_BUILTIN_POSITION;
		if (skd_ir_bind_find(bto_ast_ref(attr)->name, &kind, &builtin)) {
			binding.kind = (SKDUint8)kind;
			binding.number = kind == SKD_IR_BIND_BUILTIN
				? (SKDUint32)builtin
				: bto_build_attribute_number(attr, 0);
			binding.index = (SKDUint8)bto_build_attribute_number(attr, 1);
		}
	}
	if (binding.kind == SKD_IR_BIND_CONSTANT && bto_ast_attribute(node, SKD_STRING("heap"))) {
		binding.kind = SKD_IR_BIND_HEAP;
	}
	// Non-float inputs and outputs are flat unless an interpolate attribute is given.
	if ((type->kind == SKD_TYPE_KIND_SCALAR || type->kind == SKD_TYPE_KIND_VECTOR)
	 && skd_type_scalar_of(type).kind != SKD_SCALAR_KIND_FLOAT)
	{
		binding.interpolate = SKD_IR_INTERPOLATE_FLAT;
	}
	if (interpolate) {
		binding.interpolate = (SKDUint8)bto_build_attribute_number(interpolate, 0);
	}
	return binding;
}

static BTOASTNodes bto_build_fields(const BTOASTNode* type) {
	const BTOASTNode* const structure = bto_ast_struct_of(type);
	return structure ? bto_ast_fields(structure) : skd_agg(BTOASTNodes){ SKD_NULLPTR, 0 };
}

static SKDBool bto_build_bound_equal(const void* udata, SKDUint32 id, const void* key) {
	const SKDIRGlobal* const global = ((const BTOBuild*)udata)->builder.globals[id];
	const SKDIRGlobal* const want = (const SKDIRGlobal*)key;
	return global->symbol.type == want->symbol.type && global->binding.kind == want->binding.kind
	    && global->binding.number == want->binding.number
	    && skd_string_equal(global->symbol.name, want->symbol.name);
}

static SKDUint32 bto_build_bound(BTOBuild* build, const BTOASTNode* field, SKDIRBinding binding) {
	const SKDString name = bto_ast_ref(field)->name;
	const SKDUint32 id = (SKDUint32)skd_vec_length(build->builder.globals);
	SKDIRGlobal want;
	SKDUint32 found = 0;
	skd_memory_fill(&want, 0, sizeof want);
	want.symbol.name = name;
	want.symbol.type = field->resolved;
	want.binding = binding;
	const SKDUint64 hash = skd_hash_string(SKD_HASH_SEED, name);
	SKDUint64 key = skd_hash_u64(hash, skd_hash_key(want.symbol.type));
	key = skd_hash_u32(skd_hash_u32(key, binding.kind), binding.number);
	if (skd_table_find(&build->bound, key, bto_build_bound_equal, build, &want, &found)) {
		return found;
	}
	binding.interpolate = 0;
	SKDIRGlobal* const global = skd_ir_global_bind(&build->builder, name, field->resolved, binding);
	global->symbol.file = bto_build_file(field);
	skd_table_insert(build->ctx, &build->bound, key, id);
	return id;
}

static const SKDType* bto_build_signature(BTOBuild* build, const BTOASTNode* fn,
                                          SKDIRBindings* inputs)
{
	SKDContext* const ctx = build->ctx;
	const BTOASTNode* const written = bto_ast_param_count(fn) != 0
		? bto_ast_expr(bto_ast_child(fn, 0))->type
		: SKD_NULLPTR;
	const BTOASTNodes fields = bto_build_fields(written);
	const SKDLength count = skd_slice_length(fields);
	SKDArena* const scratch = skd_acquire_scratch(ctx);
	const SKDType** const params =
		SKD_ALLOC_ARRAY(ctx, &scratch->allocator, const SKDType*, count + 1, false);
	const SKDType* type = SKD_NULLPTR;
	SKDLength arity = 0;
	params[0] = skd_type_result(fn->resolved);
	skd_slice_new(ctx, inputs, build->builder.allocator, SKD_NULLPTR, count);
	skd_vec_clear(build->inputs);
	for (SKDLength i = 0; i < count; i++) {
		const BTOASTNode* const field = skd_slice_load(fields, i);
		const SKDIRBinding binding = bto_build_binding(field);
		if (skd_ir_bind_set((SKDIRBind)binding.kind) != SKD_IR_SET_NONE) {
			const SKDUint32 global = bto_build_bound(build, field, binding);
			skd_vec_push(ctx, build->inputs, skd_ir_literal(global));
		} else {
			skd_vec_push(ctx, build->inputs, skd_ir_value((SKDIRValue)arity + 1));
			skd_slice_store(*inputs, arity, binding);
			params[++arity] = field->resolved;
		}
	}
	*inputs = skd_agg(SKDIRBindings){ skd_slice_data(*inputs), arity };
	SKDType value = skd_type_compose(SKD_TYPE_KIND_SIGNATURE, params, arity + 1);
	value.as.signature.arity = arity;
	skd_type_intern(&build->builder.module->types, ctx, value, &type);
	skd_release_scratch(ctx, scratch);
	return type;
}

static void bto_build_function(BTOBuild* build, const BTOASTNode* fn) {
	const BTOASTNode* const body = bto_ast_body(fn);
	const SKDUint8 stage = bto_ast_stage(fn);
	const SKDBool entry = stage != SKD_IR_STAGE_NONE;
	const SKDBool exported = entry || bto_ast_attribute(fn, SKD_STRING("export"));
	const SKDIRLinkage linkage = exported ? SKD_IR_LINKAGE_EXPORT : SKD_IR_LINKAGE_INTERNAL;
	SKDIRBuilder* const builder = &build->builder;
	SKDIRBindings inputs = { SKD_NULLPTR, 0 };
	skd_ir_builder_locate(builder, fn->location[0]);
	const SKDString name = bto_ast_ref(fn)->name;
	const SKDBool generic = bto_ast_templated(fn);
	const SKDType* signature = fn->resolved;
	if (entry) {
		signature = bto_build_signature(build, fn, &inputs);
	} else if (generic) {
		signature = bto_build_template_type(build, fn);
	}
	SKDIRFunction* const result = skd_ir_function_begin(builder, name, signature, linkage, generic);
	const BTOASTNode* const inlining = bto_ast_attribute(fn, SKD_STRING("inline"));
	result->scope = BTO_AST_SCOPE(fn);
	result->stages = BTO_AST_STAGES(fn);
	result->symbol.file = bto_build_file(fn);
	result->method = bto_ast_method(fn);
	result->inlining = !inlining
		? SKD_IR_INLINE_AUTO
		: (bto_build_attribute_number(inlining, 0) ? SKD_IR_INLINE_ALWAYS : SKD_IR_INLINE_NEVER);
	skd_ir_builder_block(builder, 0)->fast = bto_ast_math(fn, 0);
	skd_map_clear(&build->variables);
	skd_set_clear(&build->indexed);
	bto_build_find_indexed(build, body);
	build->unreachable = false;
	if (entry) {
		const BTOASTNode* const size = bto_ast_attribute(fn, SKD_STRING("workgroup_size"));
		result->stage = stage;
		const BTOASTNode* const early = bto_ast_attribute(fn, SKD_STRING("early_depth_test"));
		result->modes = early ? SKD_IR_MODE_EARLY_DEPTH : 0;
		for (SKDLength n = SKD_COUNTOF(result->workgroup), i = 0; i < n; i++) {
			result->workgroup[i] = size && i < bto_ast_count_items(size, 0)
				? bto_build_attribute_number(size, i)
				: 1;
		}
		result->inputs = inputs;
		const BTOASTNodes outputs = bto_build_fields(bto_ast_expr(fn)->type);
		const SKDLength count = skd_slice_length(outputs);
		skd_slice_new(build->ctx, &result->outputs, builder->allocator, SKD_NULLPTR, count);
		for (SKDLength i = 0; i < count; i++) {
			const BTOASTNode* const output = skd_slice_load(outputs, i);
			const BTOASTNode* const depth = bto_ast_attribute(output, SKD_STRING("depth"));
			skd_slice_store(result->outputs, i, bto_build_binding(output));
			if (depth && bto_ast_count_items(depth, 0) == 1) {
				result->modes |= skd_ir_depth_mode((SKDIRDepth)bto_build_attribute_number(depth, 0));
			}
		}
		// Only the fields of the parameter are bound to the inputs.
		bto_build_declare(build, bto_ast_child(fn, 0), SKD_IR_NONE, BTO_BUILD_LOCAL_INPUTS);
	}
	const SKDType* const type = result->symbol.type;
	SKDLength functions = 0;
	const SKDLength fixed = skd_type_static_first(type, &functions);
	SKDIRValue next = (SKDIRValue)skd_type_constants(type) + 1;
	SKDIRValue constant = (SKDIRValue)skd_type_constant_index(type, fixed) + 1;
	build->first = fixed + 1 - constant;
	for (SKDLength n = entry ? 0 : bto_ast_param_count(fn), i = 0; i < n; i++) {
		const BTOASTNode* const decl = bto_ast_child(fn, i);
		const SKDType* const param = skd_slice_load(skd_type_params(type), i);
		if (skd_type_is_function(param)) {
			bto_build_declare(build, decl, bto_build_name(build, param), BTO_BUILD_LOCAL_VALUE);
		} else if (skd_type_is_static(type, i)) {
			bto_build_declare(build, decl, skd_ir_value(constant++), BTO_BUILD_LOCAL_VALUE);
		} else {
			bto_build_bind(build, decl, skd_ir_value(next++));
		}
	}
	const BTOASTNode* const with = bto_ast_with(fn);
	bto_build_enter(build);
	for (SKDLength n = with ? with->count : 0, i = 0; i < n; i++) {
		const BTOASTNode* const param = bto_ast_child(with, i);
		const SKDIROperand value = entry
			? bto_build_value(build, SKD_IR_UNDEF, param->resolved, SKD_NULLPTR, 0)
			: skd_ir_value(next++);
		bto_build_bind(build, param, value);
		bto_build_with(build, param);
	}
	bto_build_statements(build, bto_ast_children(body));
	bto_build_leave(build);
	bto_build_terminate(build, SKD_IR_RETURN);
	skd_ir_function_end(builder);
}

static void bto_build_import(BTOBuild* build, const BTOASTNode* node) {
	const SKDBool exported = bto_ast_attribute(node, SKD_STRING("export"));
	const SKDBool primitive = bto_ast_attribute(node, SKD_STRING("opcode"));
	const SKDBool intrinsic = bto_ast_attribute(node, SKD_STRING("intrinsic"));
	const SKDBool generic = !primitive && bto_ast_templated(node);
	const SKDString name = bto_ast_ref(node)->name;
	const BTOBuildNodes* const nodes = generic ? &build->templates : &build->functions;
	SKDUint32 found = 0;
	if (bto_ast_body(node) || (primitive && !exported)
	 || skd_set_find(skd_pointer, nodes, node, &found))
	{
		return;
	}
	const SKDType* const type = generic ? bto_build_template_type(build, node) : node->resolved;
	SKDIRFunction* const fn = skd_ir_function_declare(&build->builder, name, type, generic);
	fn->scope = BTO_AST_SCOPE(node);
	fn->stages = BTO_AST_STAGES(node);
	fn->symbol.file = bto_build_file(node);
	fn->method = bto_ast_method(node);
	if (primitive || (intrinsic && exported)) {
		fn->symbol.linkage = SKD_IR_LINKAGE_EXPORT;
	}
	if (primitive) {
		fn->opcode = (SKDUint16)*skd_slice_data(node->constant->values);
	} else if (intrinsic) {
		fn->intrinsic = (SKDUint8)*skd_slice_data(node->constant->values);
	}
	bto_build_register(build, generic, node);
}

static void bto_build_export(BTOBuild* build, const BTOASTNode* node) {
	if (!bto_ast_attribute(node, SKD_STRING("export"))) {
		return;
	} else if (node->kind == BTO_AST_CONST || bto_ast_is_feature(node)) {
		const SKDUint32 global = bto_build_global(build, node);
		skd_ir_builder_global(&build->builder, global)->symbol.linkage = SKD_IR_LINKAGE_EXPORT;
	} else if (bto_ast_is_type(node)) {
		const SKDString name = bto_ast_ref(node)->name;
		skd_ir_alias_add(&build->builder, name, node->resolved, bto_build_file(node));
	}
}

enum BTOBuildPass {
	BTO_BUILD_PASS_IMPORT,
	BTO_BUILD_PASS_REGISTER,
	BTO_BUILD_PASS_DEFINE
};
typedef enum BTOBuildPass BTOBuildPass;

static void bto_build_nodes(BTOBuild* build, BTOASTNodes decls, BTOBuildPass pass) {
	SKDUint32 id = 0;
	for skd_slice_each(BTOASTNode* const, elem, decls) {
		BTOASTNode* const node = *elem;
		if (node->kind != BTO_AST_FN) {
			if (pass == BTO_BUILD_PASS_IMPORT) {
				bto_build_export(build, node);
			}
		} else if (pass == BTO_BUILD_PASS_IMPORT) {
			bto_build_import(build, node);
		} else if (bto_ast_body(node) && pass == BTO_BUILD_PASS_REGISTER) {
			bto_build_register(build, bto_ast_templated(node), node);
		} else if (bto_ast_body(node) && !bto_build_find_function(build, node, &id)) {
			bto_build_function(build, node);
		}
	}
}

static void bto_build_files(BTOBuild* build) {
	const BTOAST* const ast = build->ast;
	const SKDAllocator* const allocator = build->builder.allocator;
	SKDIRFiles* const files = &build->builder.module->files;
	SKDIRFile* const file = SKD_ALLOC(build->ctx, allocator, SKDIRFile, false);
	skd_slice_clone(build->ctx, &file->name, allocator, ast->name);
	skd_slice_clone(build->ctx, &file->path, allocator, ast->path);
	file->hash = ast->hash;
	*files = skd_agg(SKDIRFiles){ file, 1 };
}

#define BTO_BUILD_SCRATCH(o, V, H, M, S) \
	S(o, functions, 64) S(o, templates, 16) S(o, indexed, 16) M(o, keys, 16) H(o, globals_by_node) \
	H(o, bound) M(o, variables, 64) V(o, loops, BTOBuildLoop, 16) V(o, branches, SKDBool, 16) \
	V(o, values, SKDIROperand, 256) V(o, inputs, SKDIROperand, 16) V(o, scopes, BTOBuildScope, 8)

BTOBuild* bto_build_new(BTOAST* ast, SKDIRModule* module, SKDContext* ctx) {
	BTOBuild* const build = SKD_ALLOC(ctx, &module->arena.allocator, BTOBuild, true);
	build->ast = ast;
	build->ctx = ctx;
	skd_acquire_scratch_members(BTO_BUILD_SCRATCH, build)
	skd_ir_builder_init(&build->builder, module, ctx);
	bto_build_files(build);
	return build;
}

void bto_build_delete(BTOBuild* build) {
	SKDContext* const ctx = build->ctx;
	skd_ir_builder_fini(&build->builder);
	while (skd_vec_length(build->scopes) != 0) {
		bto_build_leave(build);
	}
	skd_release_scratch_members(BTO_BUILD_SCRATCH, build)
}

#undef BTO_BUILD_SCRATCH

static SKDStatus bto_build_end(BTOBuild* build, SKDStatus status) {
	if (status != SKD_STATUS_OK || build->status != SKD_STATUS_OK) {
		return build->status = SKD_STATUS_SEMA;
	}
	return SKD_STATUS_OK;
}

static void bto_build_bodies_since(BTOBuild* build, const BTOBuildNodes* nodes, SKDLength first) {
	for (SKDLength n = skd_vec_length(nodes->keys), i = first; i < n; i++) {
		const BTOASTNode* const node = nodes->keys[i];
		if (bto_ast_body(node)) {
			bto_build_function(build, node);
		}
	}
}

SKDStatus bto_build_part(BTOBuild* build, BTOASTNodes fns) {
	const SKDLength n_functions = skd_vec_length(build->functions.keys);
	const SKDLength n_templates = skd_vec_length(build->templates.keys);
	bto_build_nodes(build, fns, BTO_BUILD_PASS_IMPORT);
	bto_build_nodes(build, fns, BTO_BUILD_PASS_REGISTER);
	bto_build_bodies_since(build, &build->functions, n_functions);
	bto_build_bodies_since(build, &build->templates, n_templates);
	return bto_build_end(build, build->builder.status);
}

SKDStatus bto_build_rest(BTOBuild* build) {
	const BTOASTNodes decls = bto_ast_children(build->ast->root);
	bto_build_nodes(build, decls, BTO_BUILD_PASS_IMPORT);
	bto_build_nodes(build, build->ast->imported, BTO_BUILD_PASS_IMPORT);
	bto_build_nodes(build, decls, BTO_BUILD_PASS_REGISTER);
	bto_build_nodes(build, decls, BTO_BUILD_PASS_DEFINE);
	return bto_build_end(build, skd_ir_builder_finish(&build->builder));
}
