#ifndef BTO_PARSE_H
#define BTO_PARSE_H

#include "skd_common.h"
#include "skd_context.h"
#include "skd_arena.h"
#include "skd_hash.h"
#include "bto_config.h"
#include "bto_lex.h"
#include "skd_const.h"

SKD_EXTERN_C_BEGIN

// Recursive descent parser building an arena-allocated AST. Uses precedence climbing for binary
// ops. Nodes store start location and the end location of their last token.

typedef struct SKDStream      SKDStream;
typedef struct SKDType        SKDType;
typedef struct BTOASTNode     BTOASTNode;
typedef struct BTOASTLiteral  BTOASTLiteral;
typedef struct BTOASTStmt     BTOASTStmt;
typedef struct BTOASTExpr     BTOASTExpr;
typedef struct BTOASTRef      BTOASTRef;
typedef struct BTOASTDecl     BTOASTDecl;
typedef struct BTOASTPart     BTOASTPart;
typedef struct BTOAST         BTOAST;
typedef struct BTOParser      BTOParser;
typedef SKDSlice(BTOASTNode*) BTOASTNodes;

enum BTOASTKind {
#define BTO(name, ...) BTO_AST_##name,
#include "tab/ast.inl"
};
typedef enum BTOASTKind BTOASTKind;

enum BTOASTClass {
	BTO_AST_CLASS_NODE,
	BTO_AST_CLASS_LITERAL,
	BTO_AST_CLASS_STMT,
	BTO_AST_CLASS_EXPR,
	BTO_AST_CLASS_REF,
	BTO_AST_CLASS_DECL
};
typedef enum BTOASTClass BTOASTClass;

struct BTOASTNode {
	SKDUint8       kind;
	SKDUint8       op;
	SKDUint32      count;
	SKDLocation    location[2];
	const SKDType* resolved;
	SKDConst*      constant;
};

struct BTOASTLiteral {
	BTOASTNode node;
	SKDString  text;
};

struct BTOASTStmt {
	BTOASTNode  node;
	BTOASTNode* attrs;
	BTOASTNode* target;
};

struct BTOASTExpr {
	BTOASTNode  node;
	BTOASTNode* target;
	BTOASTNode* type;
};

struct BTOASTRef {
	BTOASTExpr  expr;
	SKDString   name;
	SKDUint32   index; // position of a field or enumerator, or scope with stages above it for a function, set by sema
	SKDLocation at;
};

struct BTOASTDecl {
	BTOASTRef   ref;
	BTOASTNode* attrs;
	SKDString   doc;
};

struct BTOASTPart {
	BTOASTNode*    item;
	const SKDType* type;
	SKDLength      child;
	SKDLength      part;
	SKDLength      slot;
	SKDLength      offset;
};

static const SKDUint8 BTO_AST_CLASSES[] = {
#define BTO(name, text, cls, ...) BTO_AST_CLASS_##cls,
#include "tab/ast.inl"
};

static const SKDUint8 BTO_AST_SIZES[] = {
	sizeof(BTOASTNode), sizeof(BTOASTLiteral), sizeof(BTOASTStmt), sizeof(BTOASTExpr),
	sizeof(BTOASTRef), sizeof(BTOASTDecl)
};

SKD_INLINE BTOTokenKind bto_ast_op(const BTOASTNode* node) {
	return (BTOTokenKind)node->op;
}

SKD_INLINE BTOTokenKind bto_ast_operator(const BTOASTNode* node) {
	const SKDBool compound = node->kind == BTO_AST_ASSIGN && node->op != BTO_TOKEN_ASSIGN;
	return (BTOTokenKind)(compound ? node->op + 1 : node->op);
}

SKD_INLINE BTOASTNode** bto_ast_slots(const BTOASTNode* node) {
	return (BTOASTNode**)((SKDUint8*)node + BTO_AST_SIZES[BTO_AST_CLASSES[node->kind]]);
}

SKD_INLINE BTOASTNode* bto_ast_child(const BTOASTNode* node, SKDLength index) {
	return bto_ast_slots(node)[index];
}

SKD_INLINE BTOASTNodes bto_ast_children(const BTOASTNode* node) {
	return skd_agg(BTOASTNodes){ bto_ast_slots(node), node->count };
}

SKD_INLINE BTOASTLiteral* bto_ast_literal(const BTOASTNode* node) {
	return (BTOASTLiteral*)node;
}

SKD_INLINE BTOASTStmt* bto_ast_stmt(const BTOASTNode* node) {
	return (BTOASTStmt*)node;
}

SKD_INLINE BTOASTExpr* bto_ast_expr(const BTOASTNode* node) {
	return (BTOASTExpr*)node;
}

SKD_INLINE BTOASTRef* bto_ast_ref(const BTOASTNode* node) {
	return (BTOASTRef*)node;
}

SKD_INLINE BTOASTDecl* bto_ast_decl(const BTOASTNode* node) {
	return (BTOASTDecl*)node;
}

SKD_INLINE SKDString bto_ast_text(const BTOASTNode* node) {
	const SKDUint8 cls = BTO_AST_CLASSES[node->kind];
	const SKDString none = { SKD_NULLPTR, 0 };
	return cls >= BTO_AST_CLASS_REF
		? bto_ast_ref(node)->name
		: (cls == BTO_AST_CLASS_LITERAL ? bto_ast_literal(node)->text : none);
}

SKD_INLINE SKDString bto_ast_doc(const BTOASTNode* node) {
	const SKDString none = { SKD_NULLPTR, 0 };
	return BTO_AST_CLASSES[node->kind] == BTO_AST_CLASS_DECL ? bto_ast_decl(node)->doc : none;
}

SKD_INLINE BTOASTNode* bto_ast_type(const BTOASTNode* node) {
	return BTO_AST_CLASSES[node->kind] >= BTO_AST_CLASS_EXPR ? bto_ast_expr(node)->type : SKD_NULLPTR;
}

SKD_INLINE SKDBool bto_ast_method(const BTOASTNode* fn) {
	return fn->op == BTO_TOKEN_DOT;
}

SKD_INLINE BTOASTNode* bto_ast_designated(const BTOASTNode* node) {
	return bto_ast_expr(bto_ast_expr(node)->target)->target;
}

SKD_INLINE BTOASTNode* bto_ast_named(const BTOASTNode* node) {
	return node->kind == BTO_AST_IDENT ? bto_ast_expr(node)->target : SKD_NULLPTR;
}

SKD_INLINE SKDArg bto_ast_arg(const BTOASTNode* node) {
	const SKDLanes none = { SKD_NULLPTR, 0 };
	const SKDLanes values = node->constant ? node->constant->values : none;
	return skd_arg_value(node->resolved, skd_slice_data(values), skd_slice_length(values));
}

SKD_INLINE SKDBool bto_ast_is_const_param(const BTOASTNode* node) {
	return node->kind == BTO_AST_PARAM && node->op == BTO_TOKEN_CONST;
}

SKD_INLINE SKDBool bto_ast_per_instance(const BTOASTNode* node) {
	return node->kind == BTO_AST_CONST && (node->count != 0 || node->op == BTO_TOKEN_FOR)
	    && !node->constant && node->resolved
	    && node->resolved->kind != SKD_TYPE_KIND_SIGNATURE
	    && node->resolved->kind != SKD_TYPE_KIND_POISON;
}

SKD_INLINE SKDBool bto_ast_is_feature(const BTOASTNode* node) {
	return node->kind == BTO_AST_STRUCT && node->op == BTO_TOKEN_FEATURE;
}

SKD_INLINE SKDBool bto_ast_templated(const BTOASTNode* fn) {
	return skd_type_is_generic(fn->resolved) || skd_type_takes_functions(fn->resolved);
}

SKD_INLINE SKDBool bto_ast_is_whole(const BTOASTNode* item) {
	return item->kind != BTO_AST_SPREAD && item->kind != BTO_AST_KEY_VALUE;
}

SKD_INLINE SKDLength bto_ast_count_parts(const BTOASTNode* item) {
	if (item->kind == BTO_AST_KEY_VALUE) {
		return bto_ast_ref(item)->index;
	}
	return bto_ast_is_whole(item) ? 1 : skd_type_length(item->resolved);
}

SKD_INLINE const SKDType* bto_ast_part_type(const BTOASTNode* item, SKDLength part) {
	if (item->kind == BTO_AST_KEY_VALUE) {
		return bto_ast_child(item, 1)->resolved;
	}
	return bto_ast_is_whole(item) ? item->resolved : skd_type_member(item->resolved, part);
}

SKD_INLINE const SKDUint64* bto_ast_part_values(const BTOASTPart* part) {
	return part->item->constant
		? skd_slice_data(part->item->constant->values) + part->offset
		: SKD_NULLPTR;
}

SKD_INLINE SKDArg bto_ast_part_arg(const BTOASTPart* part) {
	const SKDType* const type = bto_ast_part_type(part->item, part->part);
	const SKDUint64* const values = bto_ast_part_values(part);
	return skd_arg_value(type, values, values ? skd_const_count(type) : 0);
}

SKD_INLINE SKDConst bto_ast_part_const(const BTOASTPart* part) {
	const SKDType* const type = bto_ast_part_type(part->item, part->part);
	SKDUint64* const values = skd_slice_data(part->item->constant->values) + part->offset;
	const SKDConst value = { type, { values, skd_const_count(type) } };
	return value;
}

#define bto_ast_each_part(it, list, first) \
	(BTOASTPart it = bto_ast_part_first(list, first); it.item; bto_ast_part_next(list, &it))
#define bto_ast_each_arg(it, call) \
	(BTOASTPart it = bto_ast_arg_first(call); it.item; bto_ast_part_next(call, &it))

SKD_INLINE SKDBool bto_ast_is_placeholder(const BTOASTNode* binding) {
	return skd_string_equal(bto_ast_ref(binding)->name, SKD_STRING("_"));
}

SKD_INLINE SKDLength bto_ast_count_pattern(const BTOASTNode* pattern) {
	return pattern->count - (bto_ast_child(pattern, pattern->count - 1)->kind == BTO_AST_SPREAD);
}

SKD_INLINE SKDUint64 bto_ast_bit_width(const BTOASTNode* field) {
	return *skd_slice_data(bto_ast_child(field, 1)->constant->values);
}

SKD_INLINE SKDUint64 bto_ast_bit_mask(const BTOASTNode* field) {
	const SKDUint64 width = bto_ast_bit_width(field);
	return width == 64 ? ~(SKDUint64)0 : ((SKDUint64)1 << width) - 1;
}

SKD_INLINE SKDBool bto_ast_is_for_in(const BTOASTNode* loop) {
	const BTOASTNode* const init = bto_ast_child(loop, 0);
	return init && init->kind == BTO_AST_DECL;
}

SKD_INLINE SKDBool bto_ast_is_for_in_keys(const BTOASTNode* loop) {
	const BTOASTNode* const source = bto_ast_child(loop, 1);
	const SKDType* const type = source->resolved;
	return source->kind == BTO_AST_RANGE || type->kind == SKD_TYPE_KIND_ENUM
	    || type->kind == SKD_TYPE_KIND_DOMAIN;
}

SKD_INLINE BTOASTNodes bto_ast_attrs(const BTOASTNode* node) {
	const SKDUint8 cls = BTO_AST_CLASSES[node->kind];
	const BTOASTNode* const attrs = cls == BTO_AST_CLASS_DECL
		? bto_ast_decl(node)->attrs
		: (cls == BTO_AST_CLASS_STMT ? bto_ast_stmt(node)->attrs : SKD_NULLPTR);
	const BTOASTNodes none = { SKD_NULLPTR, 0 };
	return attrs ? bto_ast_children(attrs) : none;
}

#define BTO_AST_SCOPE(fn)  ((SKDUint8)(bto_ast_ref(fn)->index & 0xffu))
#define BTO_AST_STAGES(fn) ((SKDUint8)(bto_ast_ref(fn)->index >> 8))
#define BTO_AST_TAG(scope, stages) ((SKDUint32)(scope) | (SKDUint32)(stages) << 8)

struct BTOAST {
	SKDArena    arena;    // backed by the context's system allocator
	SKDString   name;
	SKDString   path;
	SKDString   source;
	SKDLines    lines;    // backed by BTOAST::arena
	SKDDigest   hash;
	BTOASTNode* root;
	BTOASTNodes imported; // nodes made by sema for exports of the imports
};

struct BTOParser {
	SKDContext*                          ctx;
	SKDStatus                            status;
	BTOAST*                              ast;
	BTOLexer                             lexer;
	SKDArray(BTOToken, BTO_PARSE_TOKENS) tokens;
	SKDLength                            next;
	BTOToken                             token; // reads as the end of the input while the parser unwinds
	BTOToken                             held;  // the real token while the parser unwinds
	SKDUint32                            depth;
	SKDUint32                            peak;
	SKDLength                            open;
	SKDBool                              header;
	SKDBool                              unwinding;
	SKDLocation                          last;
};

SKD_API SKDString bto_ast_kind_name(BTOASTKind kind);
SKD_API const BTOASTNode* bto_ast_attribute(const BTOASTNode* node, SKDString name);
SKD_API const BTOASTNode* bto_ast_any_hit(const BTOAST* ast);
SKD_API SKDUint32 bto_ast_intrinsic(const BTOASTNode* fn);
SKD_API SKDLength bto_ast_count_items(const BTOASTNode* list, SKDLength first);
SKD_API BTOASTPart bto_ast_part_first(const BTOASTNode* list, SKDLength first);
SKD_API BTOASTPart bto_ast_arg_first(const BTOASTNode* call);
SKD_API void bto_ast_part_next(const BTOASTNode* list, BTOASTPart* part);
SKD_API BTOASTPart bto_ast_find_part(const BTOASTNode* list, SKDLength first, SKDLength slot);
SKD_API BTOASTPart bto_ast_find_arg(const BTOASTNode* call, SKDLength slot);
SKD_API SKDBool bto_ast_find_arg_value(const BTOASTNode* list, SKDLength first, SKDLength slot,
                                       const BTOASTNode** from, SKDUint64* value);
SKD_API SKDUint8 bto_ast_stage(const BTOASTNode* fn);
SKD_API SKDUint8 bto_ast_math(const BTOASTNode* node, SKDUint8 otherwise);
SKD_API BTOASTNode* bto_ast_body(const BTOASTNode* fn);
SKD_API BTOASTNode* bto_ast_with(const BTOASTNode* fn);
SKD_API BTOASTNode* bto_ast_requires(const BTOASTNode* fn);
SKD_API BTOASTNode* bto_ast_params(const BTOASTNode* structure);
SKD_API BTOASTNode* bto_ast_generics(const BTOASTNode* fn);
SKD_API SKDLength bto_ast_param_count(const BTOASTNode* fn);

SKD_API const BTOASTNode* bto_ast_struct_of(const BTOASTNode* type);
SKD_API SKDBool bto_ast_is_type(const BTOASTNode* node);
SKD_API const BTOASTNode* bto_ast_chosen(const BTOASTNode* node);
SKD_API SKDBool bto_ast_has_const_params(const BTOASTNode* fn);
SKD_API SKDUint8 bto_ast_scope(const BTOASTNode* node);
SKD_API SKDBool bto_ast_endless(const BTOASTNode* loop);
SKD_API SKDBool bto_ast_declared(const BTOASTNode* node, SKDString space);

SKD_INLINE SKDBool bto_ast_primitive(const BTOASTNode* fn) {
	return bto_ast_attribute(fn, SKD_STRING("opcode"))
	    || bto_ast_attribute(fn, SKD_STRING("intrinsic"));
}

SKD_INLINE SKDUint32 bto_ast_opcode(const BTOASTNode* fn) {
	return fn->constant && bto_ast_attribute(fn, SKD_STRING("opcode"))
		? (SKDUint32)*skd_slice_data(fn->constant->values)
		: 0;
}

SKD_INLINE BTOASTNodes bto_ast_fields(const BTOASTNode* structure) {
	const BTOASTNode* const fields = bto_ast_expr(structure)->target;
	if (fields) {
		return bto_ast_children(fields);
	}
	return skd_agg(BTOASTNodes){ bto_ast_slots(structure), bto_ast_param_count(structure) };
}

SKD_API void bto_ast_init(BTOAST* ast, SKDContext* ctx);
SKD_API SKDBool bto_ast_new(SKDContext* ctx, BTOAST* ast, BTOASTKind kind, SKDLocation loc,
                            BTOASTNode* const* children, SKDLength count, SKDLength spare,
                            BTOASTNode** result);
SKD_API void bto_ast_fini(BTOAST* ast);

SKD_API void bto_parse_init(BTOParser* parser, BTOAST* ast);
SKD_API SKDStatus bto_parse(BTOParser* parser, SKDString name, SKDString source, SKDContext* ctx);

SKD_API void bto_ast_print(SKDStream* stream, const BTOAST* ast);
SKD_API SKDDiagnostic bto_ast_diagnostic(const BTOAST* ast, SKDStatus status, SKDLocation loc);
SKDDiagnostic bto_ast_locate(const void* udata, SKDLocation at);
SKD_API SKDDiagnostic bto_ast_attach(const BTOAST* ast, SKDStatus status, SKDLocation loc,
                                     SKDDiagnosticKind kind);
SKD_API SKDBool bto_ast_poisoned(const BTOASTNode* node);
SKD_API SKDBool bto_parse_is(BTOTokenKind kind, BTOTokenFlag flag);
SKD_API const BTOASTNode* bto_ast_find(const BTOASTNode* node, SKDLocation offset);

SKD_EXTERN_C_END

#endif
