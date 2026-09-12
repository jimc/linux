// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Modules tree lookup accelerated with Bonsai Trees
 *
 * Copyright (C) 2015 Peter Zijlstra
 * Copyright (C) 2015 Rusty Russell
 * Copyright (C) 2026 Jim Cromie
 */

#include <linux/module.h>
#include <linux/seqlock.h>
#include <linux/bonsai_tree.h>
#include "internal.h"

/*
 * Use a latched Bonsai Tree pair for __module_address(); this allows us to use
 * lockless, NMI-safe O(1) lookups of the module address from any context.
 */

static void __mod_tree_insert_single(struct bonsai_tree *bt, struct module *mod)
{
	for_each_mod_mem_type(type) {
		struct module_memory *mem = &mod->mem[type];

		if (mem->size) {
			unsigned long s = (unsigned long)mem->base;
			unsigned long e = s + mem->size - 1;

			bonsai_store_range(bt, s, e, mod, GFP_KERNEL);
		}
	}
}

void mod_tree_insert(struct module *mod)
{
	write_seqcount_latch_begin(&mod_tree.seq);
	__mod_tree_insert_single(&mod_tree.tree[0], mod);
	write_seqcount_latch(&mod_tree.seq);
	__mod_tree_insert_single(&mod_tree.tree[1], mod);
	write_seqcount_latch_end(&mod_tree.seq);
}

static void __mod_tree_remove_init_single(struct bonsai_tree *bt, struct module *mod)
{
	for_class_mod_mem_type(type, init) {
		struct module_memory *mem = &mod->mem[type];

		if (mem->size) {
			unsigned long e = (unsigned long)mem->base + mem->size - 1;

			bonsai_invalidate(bt, e);
		}
	}
}

void mod_tree_remove_init(struct module *mod)
{
	write_seqcount_latch_begin(&mod_tree.seq);
	__mod_tree_remove_init_single(&mod_tree.tree[0], mod);
	write_seqcount_latch(&mod_tree.seq);
	__mod_tree_remove_init_single(&mod_tree.tree[1], mod);
	write_seqcount_latch_end(&mod_tree.seq);
}

static void __mod_tree_remove_single(struct bonsai_tree *bt, struct module *mod)
{
	for_each_mod_mem_type(type) {
		struct module_memory *mem = &mod->mem[type];

		if (mem->size) {
			unsigned long e = (unsigned long)mem->base + mem->size - 1;

			bonsai_invalidate(bt, e);
		}
	}
}

void mod_tree_remove(struct module *mod)
{
	write_seqcount_latch_begin(&mod_tree.seq);
	__mod_tree_remove_single(&mod_tree.tree[0], mod);
	write_seqcount_latch(&mod_tree.seq);
	__mod_tree_remove_single(&mod_tree.tree[1], mod);
	write_seqcount_latch_end(&mod_tree.seq);
}

struct module *mod_find(unsigned long addr, struct mod_tree_root *tree)
{
	unsigned int seq, idx;
	struct module *mod;

	do {
		seq = read_seqcount_latch(&tree->seq);
		idx = seq & 0x01;
		mod = bonsai_lookup(&tree->tree[idx], addr);
		if (mod && !within_module(addr, mod))
			mod = NULL;
	} while (read_seqcount_latch_retry(&tree->seq, seq));

	return mod;
}
