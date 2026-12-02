#include "skd_ir_pass.h"
#include "skd_context.h"
#include "skd_system.h"

void skd_ir_pass_init(SKDIRPass* pass, SKDIRModule* module, SKDContext* ctx) {
	skd_memory_fill(pass, 0, sizeof *pass);
	pass->module = module;
	pass->ctx = ctx;
	skd_ir_editor_init(&pass->editor, module, ctx);
	pass->arena = skd_acquire_scratch(pass->ctx);
}

void skd_ir_pass_fini(SKDIRPass* pass) {
	skd_release_scratch(pass->ctx, pass->arena);
	skd_ir_editor_fini(&pass->editor);
}

static void skd_ir_pass_rewrite_block(const SKDIRPass* pass, SKDIRBlock* block, SKDLength* folded) {
	for (; block; block = skd_ir_next(pass->function, block)) {
		for skd_slice_each(SKDIRSlot, elem, block->insts) {
			const SKDIRInst* const inst = elem->inst;
			const SKDBool live = skd_ir_opcode(inst) != SKD_IR_NOP;
			skd_ir_pass_rewrite(pass, elem);
			*folded += live && skd_ir_opcode(elem->inst) == SKD_IR_NOP;
			for (SKDUint32 m = skd_ir_opcode_blocks(skd_ir_opcode(inst)), j = 0; j < m; j++) {
				skd_ir_pass_rewrite_block(pass, skd_ir_block(pass->function, inst, j), folded);
			}
		}
	}
}

static SKDBool skd_ir_pass_mark_reads(void* udata, SKDIRInst* inst) {
	SKDBitset* const read = (SKDBitset*)udata;
	const SKDIRValues operands = skd_ir_operands(inst);
	for skd_slice_enumerate(i, operands) {
		if (!skd_ir_is_literal_at(inst, i)) {
			skd_bitset_mark(read, skd_slice_load(operands, i));
		}
	}
	return true;
}

// Nops are dropped, and so are undefs nothing reads when read is given.
static void skd_ir_pass_tidy(const SKDIRPass* pass, const SKDBitset* read, SKDIRBlock* block) {
	for (; block; block = skd_ir_next(pass->function, block)) {
		SKDLength n_insts = 0;
		for skd_slice_each(const SKDIRSlot, elem, block->insts) {
			const SKDIRInst* const inst = elem->inst;
			const SKDIROpcode opcode = skd_ir_opcode(inst);
			if (opcode == SKD_IR_NOP
			 || (read && opcode == SKD_IR_UNDEF && !skd_bitset_test(read, skd_ir_result(inst))))
			{
				skd_ir_inst_erase(pass->module, pass->function, inst);
				continue;
			}
			for (SKDUint32 m = skd_ir_opcode_blocks(opcode), j = 0; j < m; j++) {
				skd_ir_pass_tidy(pass, read, skd_ir_block(pass->function, inst, j));
			}
			skd_slice_store(block->insts, n_insts++, *elem);
		}
		block->insts = skd_agg(SKDIRInsts){ skd_slice_data(block->insts), n_insts };
	}
}

// Walk the function, then put in the edits of the walk and rewrite every instruction with the
// replacements. Comparisons folded by the rewrite can be read by PHIs rewritten before them, which
// another rewrite catches. Everything after the walk is skipped when no edits were counted
// during it.
void skd_ir_pass_run_function(SKDIRPass* pass, SKDIRFunction* function, SKDIRPassWalk walk) {
	SKDContext* const ctx = pass->ctx;
	SKDIRBlock* const body = skd_ir_body(function);
	const SKDLength changed = pass->changed;
	SKDLength folded = 1;
	SKDBitset read;
	pass->function = function;
	pass->values = skd_slice_length(function->values);
	pass->drop_undefs = false;
	skd_ir_edit_begin(&pass->editor, function);
	pass->scratch = skd_acquire_scratch(ctx);
	pass->replace = skd_acquire_scratch_vec(ctx, SKDIROperand, pass->values);
	skd_vec_resize(ctx, pass->replace, pass->values);
	walk(pass);
	skd_ir_edit_end(&pass->editor);
	if (pass->changed == changed) {
		goto cleanup;
	}
	pass->values = skd_slice_length(function->values);
	skd_vec_resize(ctx, pass->replace, pass->values);
	while (folded != 0) {
		folded = 0;
		skd_ir_pass_rewrite_block(pass, body, &folded);
	}
	if (pass->drop_undefs) {
		skd_bitset_init(ctx, &read, &pass->scratch->allocator, pass->values);
		skd_ir_visit(function, body, skd_ir_pass_mark_reads, &read);
	}
	skd_ir_pass_tidy(pass, pass->drop_undefs ? &read : SKD_NULLPTR, body);
	skd_ir_compact(ctx, function, &pass->scratch->allocator);
cleanup:
	skd_release_scratch_vec(ctx, pass->replace);
	skd_release_scratch(ctx, pass->scratch);
}

void skd_ir_pass_run(SKDIRPass* pass, SKDIRPassWalk walk) {
	const SKDIRFunctions lists[2] = { pass->module->functions, pass->module->templates };
	for (SKDLength n = pass->concrete ? 1 : 2, i = 0; i < n; i++) {
		for skd_slice_each(SKDIRFunction* const, elem, lists[i]) {
			if (!skd_ir_body(*elem)) {
				continue;
			}
			skd_ir_pass_run_function(pass, *elem, walk);
		}
	}
}

void skd_ir_pass_each_block(SKDIRPass* pass, SKDIRBlock* block, SKDIRPassVisit visit) {
	for (; block; block = skd_ir_next(pass->function, block)) {
		visit(pass, block);
	}
}

void skd_ir_pass_each(SKDIRPass* pass,
                      void (*visit)(SKDIRPass* pass, SKDIRBlock* block, SKDLength at))
{
	const SKDIRFunction* const fn = pass->function;
	for skd_slice_each(SKDIRBlock* const, block, fn->blocks) {
		for (SKDLength at = 0; at < skd_slice_length((*block)->insts); at++) {
			visit(pass, *block, at);
		}
	}
}

SKDIRSlot skd_ir_pass_new_inst(SKDIRPass* pass, SKDUint32 opcode, SKDUint32 flags,
                               SKDIRValue result, const SKDIROperand* operands, SKDUint32 count,
                               SKDLocation location)
{
	SKDIRInst* const inst = skd_ir_edit_new(&pass->editor, opcode, flags, result, operands, count);
	return skd_agg(SKDIRSlot){ inst, location };
}

SKDIRSlot skd_ir_pass_new_value(SKDIRPass* pass, SKDUint32 opcode, const SKDType* type,
                                const SKDIROperand* operands, SKDUint32 count, SKDLocation location)
{
	const SKDIRValue value = skd_ir_edit_reserve(&pass->editor, 1);
	const SKDIRSlot slot = skd_ir_pass_new_inst(pass, opcode, 0, value, operands, count, location);
	skd_ir_edit_define(&pass->editor, value, type, slot.inst);
	return slot;
}

SKDUint32 skd_ir_pass_new_arm(SKDIRPass* pass, SKDUint8 fast, const SKDIRSlot* slots,
                              SKDLength count)
{
	SKDUint32 block = 0;
	skd_ir_edit_block(&pass->editor, slots, count, &block)->fast = fast;
	return block;
}

void skd_ir_pass_replace(SKDIRPass* pass, SKDIRValue value, SKDIROperand with) {
	pass->replace[value] = with;
	pass->changed++;
}

void skd_ir_pass_remove(SKDIRPass* pass, SKDIRInst* inst, SKDIROperand with) {
	skd_ir_pass_replace(pass, skd_ir_result(inst), with);
	skd_ir_inst_erase(pass->module, pass->function, inst);
	skd_ir_inst_nop(inst);
}

void skd_ir_pass_rewrite(const SKDIRPass* pass, SKDIRSlot* slot) {
	skd_ir_rewrite(pass->module, pass->ctx, pass->function, slot, pass->replace, pass->values);
}

static void skd_ir_pass_remove_incoming(SKDIRSlot* phis, SKDLength count, SKDLength edge) {
	for (SKDLength i = 0; i < count; i++) {
		skd_ir_store_operand(phis[i].inst, edge, SKD_IR_NONE);
	}
}

// Dropped code may contain a break or continue for the surrounding loop. PHI operands for that edge
// become none.
static void skd_ir_pass_drop(const SKDIRPass* pass, const SKDIRInst* inst) {
	const SKDIRFunction* const fn = pass->function;
	const SKDIROpcode opcode = skd_ir_opcode(inst);
	if (opcode == SKD_IR_CONTINUE) {
		SKDIRBlock* const body = skd_ir_block(fn, pass->loop, 0);
		const SKDLength edge = skd_ir_index(inst, 0) + 1;
		skd_ir_pass_remove_incoming(skd_slice_data(body->insts), skd_ir_count_phis(body, 0), edge);
	} else if (opcode == SKD_IR_BREAK) {
		const SKDLength edge = skd_ir_index(inst, 0);
		skd_ir_pass_remove_incoming(skd_slice_data(pass->exits), skd_slice_length(pass->exits), edge);
	} else if (skd_ir_is_if(opcode)) {
		skd_ir_pass_detach(pass, skd_ir_block(fn, inst, 0));
		skd_ir_pass_detach(pass, skd_ir_block(fn, inst, 1));
	}
}

void skd_ir_pass_detach(const SKDIRPass* pass, const SKDIRBlock* block) {
	for (; block; block = skd_ir_next(pass->function, block)) {
		for skd_slice_each(const SKDIRSlot, elem, block->insts) {
			skd_ir_pass_drop(pass, elem->inst);
		}
	}
}

// Drop everything in the block from the index on, with the blocks a dropped branch leads to.
// Anything dropped is counted as one edit.
void skd_ir_pass_cut(SKDIRPass* pass, const SKDIRBlock* block, SKDLength at) {
	const SKDLength n = skd_slice_length(block->insts);
	if (at < n) {
		skd_ir_pass_detach(pass, skd_ir_next(pass->function, block));
		pass->changed++;
	}
	for (; at < n; at++) {
		SKDIRInst* const inst = skd_slice_addr(block->insts, at)->inst;
		skd_ir_pass_drop(pass, inst);
		skd_ir_inst_erase(pass->module, pass->function, inst);
		skd_ir_inst_nop(inst);
	}
}

void skd_ir_pass_store(SKDIRPass* pass, SKDIRBlock* block, SKDVec(SKDIRSlot) out, SKDBool changed) {
	if (changed) {
		skd_slice_clone(pass->ctx, &block->insts, &pass->module->arena.allocator, skd_vec_slice(out));
	}
	skd_release_scratch_vec(pass->ctx, out);
}

void skd_ir_pass_prune_incoming(const SKDIRPass* pass, const SKDIRInst* branch, SKDIRSlot* phis,
                                SKDLength count)
{
	for (SKDLength n = skd_ir_is_if(skd_ir_opcode(branch)) ? 2 : 0, k = 0; k < n; k++) {
		if (!skd_ir_block_yields(pass->function, skd_ir_block(pass->function, branch, k))) {
			skd_ir_pass_remove_incoming(phis, count, k);
		}
	}
}

typedef struct SKDIRPassEffects SKDIRPassEffects;

struct SKDIRPassEffects {
	SKDContext*          ctx;
	const SKDIRFunction* function;
	SKDUint8*            effect;
	SKDVec(SKDUint32)    callees;
};

static SKDBool skd_ir_pass_classify(void* udata, SKDIRInst* inst) {
	SKDIRPassEffects* const fx = (SKDIRPassEffects*)udata;
	const SKDIROpcode op = skd_ir_opcode(inst);
	const SKDUint32 effect = skd_ir_effect(inst);
	const SKDType* const ref = op == SKD_IR_LOAD || op == SKD_IR_STORE
		? skd_ir_value_type(fx->function, *skd_slice_data(skd_ir_operands(inst)))
		: SKD_NULLPTR;
	if (op == SKD_IR_CALL) {
		skd_vec_push(fx->ctx, fx->callees, skd_ir_index(inst, 0));
	} else if (op == SKD_IR_IMGLOAD || (effect & SKD_IR_EFFECT_READS)
	        || (op == SKD_IR_LOAD && !skd_type_in(ref, SKD_SPACE_CONSTANT)))
	{
		*fx->effect |= SKD_IR_PASS_EFFECT_READS;
	} else if ((effect & SKD_IR_EFFECT_IMPURE) && (op < SKD_IR_IF || op == SKD_IR_KILL)) {
		*fx->effect |= SKD_IR_PASS_EFFECT_IMPURE;
	}
	*fx->effect |= (SKDUint8)(effect & SKD_IR_EFFECT_CONVERGENT);
	if (op == SKD_IR_DEMOTE) {
		*fx->effect |= SKD_IR_PASS_EFFECT_DEMOTES;
	} else if (op == SKD_IR_KILL) {
		*fx->effect |= SKD_IR_PASS_EFFECT_KILLS;
	} else if (op == SKD_IR_ISHELPERLANE) {
		*fx->effect |= SKD_IR_PASS_EFFECT_HELPER;
	} else if (op == SKD_IR_IMGSTORE || (op == SKD_IR_STORE && !skd_type_in(ref, SKD_SPACE_THREAD))) {
		*fx->effect |= SKD_IR_PASS_EFFECT_WRITES;
	}
	return true;
}

void skd_ir_pass_effects(SKDIRPass* pass) {
	SKDContext* const ctx = pass->ctx;
	const SKDIRModule* const module = pass->module;
	const SKDAllocator* const allocator = &pass->arena->allocator;
	const SKDLength count = skd_slice_length(module->functions);
	SKDUint8* const effects = SKD_ALLOC_ARRAY(ctx, allocator, SKDUint8, count + 1, true);
	SKDLength* const starts = SKD_ALLOC_ARRAY(ctx, allocator, SKDLength, count + 1, false);
	SKDLength* const next = SKD_ALLOC_ARRAY(ctx, allocator, SKDLength, count + 1, true);
	SKDUint32* const stack = SKD_ALLOC_ARRAY(ctx, allocator, SKDUint32, count + 1, false);
	SKDUint32* const order = SKD_ALLOC_ARRAY(ctx, allocator, SKDUint32, count + 1, false);
	SKDLength done = 0;
	SKDIRPassEffects fx;
	SKDBitset seen;
	skd_memory_fill(&fx, 0, sizeof fx);
	fx.ctx = ctx;
	fx.callees = skd_acquire_scratch_vec(ctx, SKDUint32, 64);
	skd_bitset_init(ctx, &seen, allocator, count);
	for (SKDLength i = 0; i < count; i++) {
		fx.function = skd_slice_load(module->functions, i);
		fx.effect = &effects[i];
		starts[i] = skd_vec_length(fx.callees);
		*fx.effect = skd_ir_body(fx.function) ? 0 : SKD_IR_PASS_EFFECT_IMPURE;
		skd_ir_visit(fx.function, skd_ir_body(fx.function), skd_ir_pass_classify, &fx);
	}
	starts[count] = skd_vec_length(fx.callees);
	skd_memory_copy(next, starts, sizeof(SKDLength) * count);
	for (SKDLength root = 0; root < count; root++) {
		SKDLength depth = !skd_bitset_test(&seen, root);
		stack[0] = (SKDUint32)root;
		skd_bitset_mark(&seen, root);
		while (depth != 0) {
			const SKDUint32 fn = stack[depth - 1];
			const SKDLength at = next[fn];
			if (at == starts[fn + 1]) {
				order[done++] = fn;
				depth--;
			} else if (!skd_bitset_test(&seen, fx.callees[at])) {
				skd_bitset_mark(&seen, fx.callees[at]);
				stack[depth++] = fx.callees[at];
			} else {
				effects[fn] |= effects[fx.callees[at]];
				next[fn]++;
			}
		}
	}
	pass->effects = effects;
	pass->order = order;
	skd_release_scratch_vec(ctx, fx.callees);
}

SKDUint8 skd_ir_pass_effect_of(const SKDUint8* effects, const SKDIRInst* inst) {
	const SKDUint32 effect = skd_ir_effect(inst);
	const SKDUint32 kept = effect & (SKD_IR_EFFECT_IMPURE | SKD_IR_EFFECT_CONVERGENT);
	const SKDUint32 reads = effect & SKD_IR_EFFECT_READS ? SKD_IR_PASS_EFFECT_READS : 0;
	return skd_ir_opcode(inst) == SKD_IR_CALL
		? effects[skd_ir_index(inst, 0)]
		: (SKDUint8)(kept | reads);
}

SKDBool skd_ir_pass_generic(const SKDIRPass* pass, const SKDIRInst* inst) {
	const SKDIREditor* const editor = &pass->editor;
	const SKDIRValue result = skd_ir_result(inst);
	const SKDIRValues operands = skd_ir_operands(inst);
	if (!skd_type_is_generic(pass->function->symbol.type)) {
		return false;
	}
	for (SKDUint32 n = skd_ir_pass_results(pass, inst), i = 0; i < n; i++) {
		if (skd_type_is_generic(skd_ir_edit_type(editor, result + i))) {
			return true;
		}
	}
	for skd_slice_enumerate(i, operands) {
		const SKDType* const type = skd_ir_is_literal_at(inst, i)
			? SKD_NULLPTR
			: skd_ir_edit_type(editor, skd_slice_load(operands, i));
		if (type && skd_type_is_generic(type)) {
			return true;
		}
	}
	return false;
}
