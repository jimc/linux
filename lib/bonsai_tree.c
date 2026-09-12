// SPDX-License-Identifier: GPL-2.0+
/*
 * Compact Potted Bonsai Range Tree
 *
 * A specialized relative-indexed range tree designed for potted
 * scratchpad allocations with dynamic u8 (28-way) -> u16 (25-way)
 * fanout and O(1) bulk teardown.
 */

#include <linux/bonsai_tree.h>
#include <linux/maple_tree.h>
#include <linux/slab.h>
#include <linux/export.h>

int bonsai_repot_to_u16(struct bonsai_tree *bt, gfp_t gfp);

static union bonsai_node *bonsai_alloc_node(struct bonsai_tree *bt,
					    enum bonsai_node_type type,
					    gfp_t gfp)
{
	union bonsai_node *node;
	unsigned int slab, offset;

	if (!bt->node_slabs) {
		bt->inline_slabs[0] = NULL;
		bt->inline_slabs[1] = NULL;
		bt->node_slabs = bt->inline_slabs;
		bt->cap_node_slabs = 2;
	}

	/* Slab 0 dynamic geometric doubling (1 -> 2 -> 4 -> 8 -> 16 nodes = 4 KiB) */
	if (bt->node_count < bt->slab0_cap_nodes) {
		node = (union bonsai_node *)((char *)bt->node_slabs[0] +
					     bt->node_count * BONSAI_NODE_SIZE);
		memset(node, 0, sizeof(*node));
		node->m.node_type = type;
		bt->node_count++;
		return node;
	}

	if (bt->node_count < BONSAI_NODES_PER_SLAB) {
		if (bt->node_count == 0) {
			bt->node_slabs[0] = kmalloc(BONSAI_NODE_SIZE, gfp);
			if (!bt->node_slabs[0])
				return NULL;
			bt->slab0_cap_nodes = 1;
			bt->num_node_slabs = 1;
		} else if (bt->node_count >= bt->slab0_cap_nodes) {
			u8 new_cap = min_t(unsigned int, BONSAI_NODES_PER_SLAB,
					   bt->slab0_cap_nodes * 2);
			void *new_slab = kmalloc(new_cap * BONSAI_NODE_SIZE, gfp);

			if (!new_slab)
				return NULL;
			memcpy(new_slab, bt->node_slabs[0], bt->node_count * BONSAI_NODE_SIZE);
			kfree(bt->node_slabs[0]);
			bt->node_slabs[0] = new_slab;
			bt->slab0_cap_nodes = new_cap;
		}

		node = (union bonsai_node *)((char *)bt->node_slabs[0] +
					     bt->node_count * BONSAI_NODE_SIZE);
		memset(node, 0, sizeof(*node));
		node->m.node_type = type;
		bt->node_count++;
		return node;
	}

	/* Beyond Slab 0: Fixed 16 KiB block-appended slabs (for large trees) */
	slab = bt->node_count >> BONSAI_SLAB_SHIFT;
	offset = bt->node_count & BONSAI_SLAB_MASK;

	if (slab >= bt->num_node_slabs) {
		if (slab >= BONSAI_MAX_NODE_SLABS)
			return NULL;

		if (slab >= bt->cap_node_slabs) {
			unsigned int new_cap = max_t(unsigned int, slab + 1, bt->cap_node_slabs * 2);
			void **new_slabs;

			if (new_cap > BONSAI_MAX_NODE_SLABS)
				new_cap = BONSAI_MAX_NODE_SLABS;

			new_slabs = kmalloc_array(new_cap, sizeof(void *), gfp);
			if (!new_slabs)
				return NULL;

			memcpy(new_slabs, bt->node_slabs, bt->num_node_slabs * sizeof(void *));
			if (bt->node_slabs != bt->inline_slabs)
				kfree(bt->node_slabs);

			bt->node_slabs = new_slabs;
			bt->cap_node_slabs = new_cap;
		}

		bt->node_slabs[slab] = kmalloc(BONSAI_SLAB_SIZE, gfp);
		if (!bt->node_slabs[slab])
			return NULL;
		bt->num_node_slabs = slab + 1;
	}

	node = (union bonsai_node *)((char *)bt->node_slabs[slab] + offset * BONSAI_NODE_SIZE);
	memset(node, 0, sizeof(*node));
	node->m.node_type = type;
	bt->node_count++;
	return node;
}

void bonsai_init(struct bonsai_tree *bt)
{
	int i;

	if (!bt)
		return;

	if (bt->node_slabs) {
		for (i = 0; i < bt->num_node_slabs; i++) {
			kfree(bt->node_slabs[i]);
			bt->node_slabs[i] = NULL;
		}
		if (bt->node_slabs != bt->inline_slabs)
			kfree(bt->node_slabs);
	}

	bt->inline_slabs[0] = NULL;
	bt->inline_slabs[1] = NULL;
	bt->node_slabs = bt->inline_slabs;
	bt->num_node_slabs = 0;
	bt->cap_node_slabs = 2;
	bt->slab0_cap_nodes = 0;
	bt->val_bytes_used = 0;
	bt->root_idx = 0;
	bt->height = 0;
	bt->node_count = 0;
	bt->data_tail_off = 0;
	bt->cur_data_slab = 0;
	bt->entry_count = 0;
	bt->is_u16 = false;
	bt->is_sealed = false;
	bt->seal_crc = 0;
	memset(bt->_pad, 0, sizeof(bt->_pad));
}
EXPORT_SYMBOL_GPL(bonsai_init);

void bonsai_init_hint(struct bonsai_tree *bt, unsigned int item_count_hint, gfp_t gfp)
{
	unsigned int approx_nodes, num_slabs, i;

	if (!bt)
		return;
	bonsai_init(bt);

	if (!item_count_hint)
		return;

	/* Rough bound: ~10 items per node */
	approx_nodes = (item_count_hint + 9) / 10;
	if (approx_nodes == 0)
		approx_nodes = 1;

	if (approx_nodes > 240)
		bt->is_u16 = true;

	if (approx_nodes <= BONSAI_NODES_PER_SLAB) {
		unsigned int cap = roundup_pow_of_two(approx_nodes);

		bt->node_slabs[0] = kmalloc(cap * BONSAI_NODE_SIZE, gfp);
		if (bt->node_slabs[0]) {
			bt->slab0_cap_nodes = cap;
			bt->num_node_slabs = 1;
		}
	} else if (approx_nodes <= 2 * BONSAI_NODES_PER_SLAB) {
		bt->slab0_cap_nodes = BONSAI_NODES_PER_SLAB;
		bt->node_slabs[0] = kmalloc(BONSAI_SLAB_SIZE, gfp);
		bt->node_slabs[1] = kmalloc(BONSAI_SLAB_SIZE, gfp);
		if (bt->node_slabs[0] && bt->node_slabs[1])
			bt->num_node_slabs = 2;
		else if (bt->node_slabs[0])
			bt->num_node_slabs = 1;
	} else {
		num_slabs = min_t(unsigned int, BONSAI_MAX_NODE_SLABS,
				  (approx_nodes + BONSAI_NODES_PER_SLAB - 1) / BONSAI_NODES_PER_SLAB);
		bt->node_slabs = kmalloc_array(num_slabs, sizeof(void *), gfp);
		if (!bt->node_slabs) {
			bt->node_slabs = bt->inline_slabs;
			return;
		}
		bt->cap_node_slabs = num_slabs;
		bt->slab0_cap_nodes = BONSAI_NODES_PER_SLAB;
		for (i = 0; i < num_slabs; i++) {
			bt->node_slabs[i] = kmalloc(BONSAI_SLAB_SIZE, gfp);
			if (!bt->node_slabs[i])
				break;
			bt->num_node_slabs++;
		}
	}
}
EXPORT_SYMBOL_GPL(bonsai_init_hint);

void bonsai_destroy(struct bonsai_tree *bt)
{
	bonsai_init(bt);
}
EXPORT_SYMBOL_GPL(bonsai_destroy);

void *bonsai_alloc_val_space(struct bonsai_tree *bt, size_t len, gfp_t gfp)
{
	unsigned int slab;
	size_t slab_cap, node_bytes;

	if (!bt || !len)
		return NULL;

	len = ALIGN(len, 8);

	if (!bt->node_slabs) {
		bt->inline_slabs[0] = NULL;
		bt->inline_slabs[1] = NULL;
		bt->node_slabs = bt->inline_slabs;
		bt->cap_node_slabs = 2;
	}

	/* Ensure slab0 is allocated at full capacity if storing values */
	if (bt->num_node_slabs == 0) {
		bt->node_slabs[0] = kmalloc(BONSAI_SLAB_SIZE, gfp);
		if (!bt->node_slabs[0])
			return NULL;
		bt->slab0_cap_nodes = BONSAI_NODES_PER_SLAB;
		bt->num_node_slabs = 1;
		bt->cur_data_slab = 0;
		bt->data_tail_off = BONSAI_SLAB_SIZE;
	} else if (bt->num_node_slabs == 1 && bt->slab0_cap_nodes < BONSAI_NODES_PER_SLAB) {
		void *full_slab = kmalloc(BONSAI_SLAB_SIZE, gfp);

		if (!full_slab)
			return NULL;
		memcpy(full_slab, bt->node_slabs[0], bt->node_count * BONSAI_NODE_SIZE);
		kfree(bt->node_slabs[0]);
		bt->node_slabs[0] = full_slab;
		bt->slab0_cap_nodes = BONSAI_NODES_PER_SLAB;
		bt->cur_data_slab = 0;
		bt->data_tail_off = BONSAI_SLAB_SIZE;
	}

	slab = bt->cur_data_slab;
	slab_cap = (slab == 0) ? ((size_t)bt->slab0_cap_nodes * BONSAI_NODE_SIZE) : BONSAI_SLAB_SIZE;
	node_bytes = (slab == (bt->node_count >> BONSAI_SLAB_SHIFT))
		? ((bt->node_count & BONSAI_SLAB_MASK) * BONSAI_NODE_SIZE)
		: ((slab < (bt->node_count >> BONSAI_SLAB_SHIFT)) ? BONSAI_SLAB_SIZE : 0);

	if (!bt->data_tail_off)
		bt->data_tail_off = slab_cap;

	if (bt->data_tail_off >= node_bytes + len) {
		bt->data_tail_off -= len;
		bt->val_bytes_used += len;
		return (char *)bt->node_slabs[slab] + bt->data_tail_off;
	}

	/* Current slab full for data, advance to next slab */
	slab++;
	if (slab >= BONSAI_MAX_NODE_SLABS)
		return NULL;

	if (slab >= bt->num_node_slabs) {
		if (slab >= bt->cap_node_slabs) {
			unsigned int new_cap = max_t(unsigned int, slab + 1, bt->cap_node_slabs * 2);
			void **new_slabs;

			if (new_cap > BONSAI_MAX_NODE_SLABS)
				new_cap = BONSAI_MAX_NODE_SLABS;

			new_slabs = kmalloc_array(new_cap, sizeof(void *), gfp);
			if (!new_slabs)
				return NULL;

			memcpy(new_slabs, bt->node_slabs, bt->num_node_slabs * sizeof(void *));
			if (bt->node_slabs != bt->inline_slabs)
				kfree(bt->node_slabs);

			bt->node_slabs = new_slabs;
			bt->cap_node_slabs = new_cap;
		}

		bt->node_slabs[slab] = kmalloc(BONSAI_SLAB_SIZE, gfp);
		if (!bt->node_slabs[slab])
			return NULL;
		bt->num_node_slabs = slab + 1;
	}

	bt->cur_data_slab = slab;
	bt->data_tail_off = BONSAI_SLAB_SIZE - len;
	bt->val_bytes_used += len;
	return (char *)bt->node_slabs[slab] + bt->data_tail_off;
}
EXPORT_SYMBOL_GPL(bonsai_alloc_val_space);

const char *bonsai_copy_string_pool(struct bonsai_tree *bt, const char *src, size_t len, gfp_t gfp)
{
	char *dst = bonsai_alloc_val_space(bt, len, gfp);

	if (!dst)
		return NULL;
	memcpy(dst, src, len);
	return dst;
}
EXPORT_SYMBOL_GPL(bonsai_copy_string_pool);

static u16 bonsai_propagate_meta(struct bonsai_tree *bt, u16 node_idx)
{
	union bonsai_node *node = bonsai_node_at(bt, node_idx);
	u16 mask = 0;
	int i, num_children;

	if (!node)
		return 0;

	if (node->m.node_type == BONSAI_TYPE_LEAF) {
		for (i = 0; i < node->l.meta.num_pivots; i++) {
			u8 tag_bit = (node->l.pivot[i] >> 60) & 0xF;

			if (tag_bit)
				mask |= BIT(tag_bit);
		}
		node->m.tag_mask = mask;
		return mask;
	}

	num_children = node->m.num_pivots + 1;
	for (i = 0; i < num_children; i++) {
		u16 child_idx = (node->m.node_type == BONSAI_TYPE_BRANCH_8)
			? node->b8.child_idx[i]
			: node->b16.child_idx[i];

		if (child_idx)
			mask |= bonsai_propagate_meta(bt, child_idx);
	}
	node->m.tag_mask = mask;
	return mask;
}

void bonsai_seal(struct bonsai_tree *bt)
{
	if (!bt)
		return;

	bt->is_sealed = true;

	if (bt->root_idx)
		bonsai_propagate_meta(bt, bt->root_idx);

	/* Shrink-to-fit: trim over-allocated slab0 tail back to exact node bytes if no values */
	if (bt->num_node_slabs == 1 && !bt->val_bytes_used &&
	    bt->node_count < bt->slab0_cap_nodes && bt->node_count > 0) {
		void *tight = krealloc(bt->node_slabs[0],
				       bt->node_count * BONSAI_NODE_SIZE,
				       GFP_KERNEL);

		if (tight) {
			bt->node_slabs[0] = tight;
			bt->slab0_cap_nodes = bt->node_count;
		}
	}

	/* Shrink slab pointer array if dynamically allocated */
	if (bt->node_slabs != bt->inline_slabs && bt->num_node_slabs < bt->cap_node_slabs) {
		void **tight_slabs = krealloc_array(bt->node_slabs,
						    bt->num_node_slabs,
						    sizeof(void *),
						    GFP_KERNEL);

		if (tight_slabs) {
			bt->node_slabs = tight_slabs;
			bt->cap_node_slabs = bt->num_node_slabs;
		}
	}

	bt->seal_crc = bonsai_calc_crc(bt);
}
EXPORT_SYMBOL_GPL(bonsai_seal);

u32 bonsai_calc_crc(const struct bonsai_tree *bt)
{
	u32 crc = ~0U;
	unsigned int s;
	void * const *slabs;

	if (!bt || !bt->root_idx || !bt->node_count)
		return 0;

	slabs = bt->node_slabs ? bt->node_slabs : (void * const *)bt->inline_slabs;
	if (!slabs)
		return 0;

	/* 0. CRC over all active unified node/data slabs */
	for (s = 0; s < bt->num_node_slabs; s++) {
		if (!slabs[s])
			continue;

		size_t slab_size = (s == 0)
			? ((size_t)bt->slab0_cap_nodes * BONSAI_NODE_SIZE)
			: BONSAI_SLAB_SIZE;

		crc = crc32_le(crc, (const unsigned char *)slabs[s], slab_size);
	}

	return crc ^ ~0U;
}
EXPORT_SYMBOL_GPL(bonsai_calc_crc);

bool bonsai_verify_crc(const struct bonsai_tree *bt)
{
	if (!bt || !bt->is_sealed || !bt->root_idx)
		return false;

	return bonsai_calc_crc(bt) == bt->seal_crc;
}
EXPORT_SYMBOL_GPL(bonsai_verify_crc);

int bonsai_clone(const struct bonsai_tree *src, struct bonsai_tree *dst, gfp_t gfp)
{
	unsigned int i;

	if (!src || !dst)
		return -EINVAL;

	bonsai_init(dst);

	if (!src->node_count || !src->root_idx)
		return 0;

	if (src->num_node_slabs > 2) {
		dst->node_slabs = kmalloc_array(src->num_node_slabs, sizeof(void *), gfp);
		if (!dst->node_slabs) {
			dst->node_slabs = dst->inline_slabs;
			return -ENOMEM;
		}
		dst->cap_node_slabs = src->num_node_slabs;
	}

	/* 0. Copy unified node and value slabs */
	for (i = 0; i < src->num_node_slabs; i++) {
		size_t slab_size = (i == 0)
			? ((size_t)src->slab0_cap_nodes * BONSAI_NODE_SIZE)
			: BONSAI_SLAB_SIZE;

		dst->node_slabs[i] = kmalloc(slab_size, gfp);
		if (!dst->node_slabs[i]) {
			bonsai_destroy(dst);
			return -ENOMEM;
		}
		memcpy(dst->node_slabs[i], src->node_slabs[i], slab_size);
		dst->num_node_slabs++;
	}

	/* 1. Copy metadata fields */
	dst->slab0_cap_nodes = src->slab0_cap_nodes;
	dst->height = src->height;
	dst->root_idx = src->root_idx;
	dst->is_u16 = src->is_u16;
	dst->is_sealed = src->is_sealed;
	dst->seal_crc = src->seal_crc;
	dst->val_bytes_used = src->val_bytes_used;
	dst->cur_data_slab = src->cur_data_slab;
	dst->data_tail_off = src->data_tail_off;
	dst->node_count = src->node_count;
	dst->entry_count = src->entry_count;

	return 0;
}
EXPORT_SYMBOL_GPL(bonsai_clone);

void bonsai_reset(struct bonsai_tree *bt)
{
	if (!bt)
		return;

	bt->root_idx = 0;
	bt->height = 0;
	bt->node_count = 0;
	bt->entry_count = 0;
	bt->is_sealed = false;
	bt->data_tail_off = 0;
	bt->cur_data_slab = 0;
	bt->val_bytes_used = 0;
}
EXPORT_SYMBOL_GPL(bonsai_reset);

int bonsai_repot(struct bonsai_tree *bt, unsigned int new_order, gfp_t gfp)
{
	/* Dynamic segmented allocator handles growth automatically */
	return 0;
}
EXPORT_SYMBOL_GPL(bonsai_repot);

static inline int leaf_find_slot(const struct bonsai_leaf *leaf, unsigned long index)
{
	int i, count = leaf->meta.num_pivots;

	for (i = 0; i < count; i++) {
		if (index <= leaf->pivot[i])
			return i;
	}
	return count;
}

static inline int branch_8_find_child(const struct bonsai_branch_8 *br, unsigned long index)
{
	int i, count = br->meta.num_pivots;

	for (i = 0; i < count; i++) {
		if (index <= br->pivot[i])
			return i;
	}
	return count;
}

static inline int branch_16_find_child(const struct bonsai_branch_16 *br, unsigned long index)
{
	int i, count = br->meta.num_pivots;

	for (i = 0; i < count; i++) {
		if (index <= br->pivot[i])
			return i;
	}
	return count;
}

void *bonsai_lookup(const struct bonsai_tree *bt, unsigned long index)
{
	union bonsai_node *curr;
	u16 curr_idx;
	u8 tag_bit = (index >> 60) & 0xF;

	if (!bt || !bt->root_idx)
		return NULL;

	if (likely(bt->height == 1)) {
		curr = (union bonsai_node *)bt->node_slabs[0];
		if (likely(curr && curr->m.node_type == BONSAI_TYPE_LEAF)) {
			if (tag_bit && curr->m.tag_mask && !(curr->m.tag_mask & BIT(tag_bit)))
				return NULL;

			int slot = leaf_find_slot(&curr->l, index);

			if (slot < curr->l.meta.num_pivots && index <= curr->l.pivot[slot])
				return curr->l.slot[slot];
			return NULL;
		}
	}

	curr_idx = bt->root_idx;
	curr = bonsai_node_at(bt, curr_idx);
	if (!curr)
		return NULL;

	while (curr->m.node_type == BONSAI_TYPE_BRANCH_8 ||
	       curr->m.node_type == BONSAI_TYPE_BRANCH_16) {
		int slot;

		if (tag_bit && curr->m.tag_mask && !(curr->m.tag_mask & BIT(tag_bit)))
			return NULL;

		if (curr->m.node_type == BONSAI_TYPE_BRANCH_8) {
			slot = branch_8_find_child(&curr->b8, index);
			curr_idx = curr->b8.child_idx[slot];
		} else {
			slot = branch_16_find_child(&curr->b16, index);
			curr_idx = curr->b16.child_idx[slot];
		}

		if (!curr_idx)
			return NULL;
		curr = bonsai_node_at(bt, curr_idx);
		if (!curr)
			return NULL;
	}

	if (curr->m.node_type == BONSAI_TYPE_LEAF) {
		if (tag_bit && curr->m.tag_mask && !(curr->m.tag_mask & BIT(tag_bit)))
			return NULL;

		int slot = leaf_find_slot(&curr->l, index);

		if (slot < curr->l.meta.num_pivots && index <= curr->l.pivot[slot])
			return curr->l.slot[slot];
	}

	return NULL;
}
EXPORT_SYMBOL_GPL(bonsai_lookup);

void *bonsai_find(const struct bonsai_tree *bt, unsigned long index)
{
	union bonsai_node *curr;
	u16 curr_idx;
	u8 tag_bit = (index >> 60) & 0xF;

	if (!bt || !bt->root_idx)
		return NULL;

	if (likely(bt->height == 1)) {
		curr = (union bonsai_node *)bt->node_slabs[0];
		if (likely(curr && curr->m.node_type == BONSAI_TYPE_LEAF)) {
			int slot;

			if (tag_bit && curr->m.tag_mask && !(curr->m.tag_mask & BIT(tag_bit)))
				return NULL;

			slot = leaf_find_slot(&curr->l, index);

			if (slot < curr->l.meta.num_pivots && index == curr->l.pivot[slot])
				return curr->l.slot[slot];
			return NULL;
		}
	}

	curr_idx = bt->root_idx;
	curr = bonsai_node_at(bt, curr_idx);
	if (!curr)
		return NULL;

	while (curr->m.node_type == BONSAI_TYPE_BRANCH_8 ||
	       curr->m.node_type == BONSAI_TYPE_BRANCH_16) {
		int slot;

		if (tag_bit && curr->m.tag_mask && !(curr->m.tag_mask & BIT(tag_bit)))
			return NULL;

		if (curr->m.node_type == BONSAI_TYPE_BRANCH_8) {
			slot = branch_8_find_child(&curr->b8, index);
			curr_idx = curr->b8.child_idx[slot];
		} else {
			slot = branch_16_find_child(&curr->b16, index);
			curr_idx = curr->b16.child_idx[slot];
		}

		if (!curr_idx)
			return NULL;
		curr = bonsai_node_at(bt, curr_idx);
		if (!curr)
			return NULL;
	}

	if (curr->m.node_type == BONSAI_TYPE_LEAF) {
		int slot;

		if (tag_bit && curr->m.tag_mask && !(curr->m.tag_mask & BIT(tag_bit)))
			return NULL;

		slot = leaf_find_slot(&curr->l, index);

		if (slot < curr->l.meta.num_pivots && index == curr->l.pivot[slot])
			return curr->l.slot[slot];
	}

	return NULL;
}
EXPORT_SYMBOL_GPL(bonsai_find);

int bonsai_invalidate(struct bonsai_tree *bt, unsigned long index)
{
	union bonsai_node *curr;
	u16 curr_idx;
	int slot;

	if (!bt || !bt->root_idx)
		return -EINVAL;

	if (WARN_ON_ONCE(bt->is_sealed))
		return -EPERM;

	if (likely(bt->height == 1)) {
		curr = (union bonsai_node *)bt->node_slabs[0];
		if (likely(curr && curr->m.node_type == BONSAI_TYPE_LEAF)) {
			slot = leaf_find_slot(&curr->l, index);

			if (slot >= curr->l.meta.num_pivots || index > curr->l.pivot[slot])
				return -ENOENT;
			if (!curr->l.slot[slot])
				return -EALREADY;

			curr->l.slot[slot] = NULL;
			bt->entry_count--;
			return 0;
		}
	}

	curr_idx = bt->root_idx;
	curr = bonsai_node_at(bt, curr_idx);
	if (!curr)
		return -EINVAL;

	while (curr->m.node_type == BONSAI_TYPE_BRANCH_8 ||
	       curr->m.node_type == BONSAI_TYPE_BRANCH_16) {
		if (curr->m.node_type == BONSAI_TYPE_BRANCH_8) {
			slot = branch_8_find_child(&curr->b8, index);
			curr_idx = curr->b8.child_idx[slot];
		} else {
			slot = branch_16_find_child(&curr->b16, index);
			curr_idx = curr->b16.child_idx[slot];
		}

		if (!curr_idx)
			return -EINVAL;
		curr = bonsai_node_at(bt, curr_idx);
		if (!curr)
			return -EINVAL;
	}

	if (curr->m.node_type == BONSAI_TYPE_LEAF) {
		slot = leaf_find_slot(&curr->l, index);

		if (slot >= curr->l.meta.num_pivots || index > curr->l.pivot[slot])
			return -ENOENT;
		if (!curr->l.slot[slot])
			return -EALREADY;

		curr->l.slot[slot] = NULL;
		bt->entry_count--;
		return 0;
	}

	return -EINVAL;
}
EXPORT_SYMBOL_GPL(bonsai_invalidate);

static int leaf_insert(struct bonsai_leaf *leaf, unsigned long index, void *val)
{
	int i, slot = leaf_find_slot(leaf, index);
	u8 tag_bit = (index >> 60) & 0xF;

	/* Exact match overwrite */
	if (slot < leaf->meta.num_pivots && leaf->pivot[slot] == index) {
		leaf->slot[slot] = val;
		if (tag_bit)
			leaf->meta.tag_mask |= BIT(tag_bit);
		return 0;
	}

	/* Check if leaf is full */
	if (leaf->meta.num_pivots >= BONSAI_LEAF_SLOTS - 1)
		return -ENOSPC;

	/* Shift elements right */
	for (i = leaf->meta.num_pivots; i > slot; i--) {
		leaf->pivot[i] = leaf->pivot[i - 1];
		leaf->slot[i] = leaf->slot[i - 1];
	}

	leaf->pivot[slot] = index;
	leaf->slot[slot] = val;
	leaf->meta.num_pivots++;
	if (tag_bit)
		leaf->meta.tag_mask |= BIT(tag_bit);
	return 0;
}

int bonsai_store_range(struct bonsai_tree *bt, unsigned long first,
		       unsigned long last, void *val, gfp_t gfp)
{
	u16 path_idx[8];
	int path_slot[8];
	int depth = 0;
	u16 curr_idx;
	union bonsai_node *curr, *leaf, *new_leaf;
	int ret, split_mid, i, d;
	u16 insert_child_idx;
	unsigned long insert_pivot;
	u16 insert_tag_mask = 0;

	if (!bt || WARN_ON_ONCE(bt->is_sealed))
		return -EPERM;

	if (!bt->is_u16 && bt->node_count >= 240) {
		ret = bonsai_repot_to_u16(bt, gfp);
		if (ret)
			return ret;
	}

	if (!bt->root_idx) {
		curr = bonsai_alloc_node(bt, BONSAI_TYPE_LEAF, gfp);
		if (!curr)
			return -ENOMEM;
		curr->l.pivot[0] = last;
		curr->l.slot[0] = val;
		curr->l.meta.num_pivots = 1;
		if ((last >> 60) & 0xF)
			curr->m.tag_mask |= BIT((last >> 60) & 0xF);
		bt->root_idx = bonsai_node_idx(bt, curr);
		bt->height = 1;
		bt->entry_count = 1;
		return 0;
	}

	/* 1. Traverse down to the leaf */
	curr_idx = bt->root_idx;
	curr = bonsai_node_at(bt, curr_idx);
	if (!curr)
		return -EINVAL;

	while (curr->m.node_type == BONSAI_TYPE_BRANCH_8 ||
	       curr->m.node_type == BONSAI_TYPE_BRANCH_16) {
		int slot;

		if (curr->m.node_type == BONSAI_TYPE_BRANCH_8) {
			slot = branch_8_find_child(&curr->b8, last);
			path_idx[depth] = curr_idx;
			path_slot[depth] = slot;
			depth++;
			curr_idx = curr->b8.child_idx[slot];
		} else {
			slot = branch_16_find_child(&curr->b16, last);
			path_idx[depth] = curr_idx;
			path_slot[depth] = slot;
			depth++;
			curr_idx = curr->b16.child_idx[slot];
		}

		if (!curr_idx)
			return -EINVAL;
		curr = bonsai_node_at(bt, curr_idx);
		if (!curr)
			return -EINVAL;
	}

	leaf = curr;
	ret = leaf_insert(&leaf->l, last, val);
	if (ret == 0) {
		if ((last >> 60) & 0xF) {
			for (d = 0; d < depth; d++) {
				union bonsai_node *anc = bonsai_node_at(bt, path_idx[d]);

				if (anc)
					anc->m.tag_mask |= BIT((last >> 60) & 0xF);
			}
		}
		bt->entry_count++;
		return 0;
	}

	/* 2. Leaf is full: split leaf into 2 leaves */
	new_leaf = bonsai_alloc_node(bt, BONSAI_TYPE_LEAF, gfp);
	if (!new_leaf)
		return -ENOMEM;

	/* Re-fetch after possible repotting */
	leaf = bonsai_node_at(bt, curr_idx);
	u16 new_leaf_idx = bonsai_node_idx(bt, new_leaf);

	if (last > leaf->l.pivot[leaf->l.meta.num_pivots - 1]) {
		/* Append-optimized: keep full leaf, put new entry in new_leaf */
		new_leaf->l.pivot[0] = last;
		new_leaf->l.slot[0] = val;
		new_leaf->l.meta.num_pivots = 1;
		if ((last >> 60) & 0xF)
			new_leaf->m.tag_mask |= BIT((last >> 60) & 0xF);
	} else {
		/* Random insertion: 50/50 midpoint split */
		split_mid = leaf->l.meta.num_pivots / 2;
		for (i = split_mid; i < leaf->l.meta.num_pivots; i++) {
			new_leaf->l.pivot[i - split_mid] = leaf->l.pivot[i];
			new_leaf->l.slot[i - split_mid] = leaf->l.slot[i];
			if ((leaf->l.pivot[i] >> 60) & 0xF)
				new_leaf->m.tag_mask |= BIT((leaf->l.pivot[i] >> 60) & 0xF);
			leaf->l.pivot[i] = 0;
			leaf->l.slot[i] = NULL;
		}
		new_leaf->l.meta.num_pivots = leaf->l.meta.num_pivots - split_mid;
		leaf->l.meta.num_pivots = split_mid;

		if (last <= leaf->l.pivot[split_mid - 1])
			leaf_insert(&leaf->l, last, val);
		else
			leaf_insert(&new_leaf->l, last, val);
	}

	insert_tag_mask = leaf->m.tag_mask | new_leaf->m.tag_mask;

	/* 3. If leaf was root (depth == 0), create a new branch root */
	if (depth == 0) {
		union bonsai_node *new_root;
		u16 new_root_idx;
		enum bonsai_node_type root_type = bt->is_u16
			? BONSAI_TYPE_BRANCH_16 : BONSAI_TYPE_BRANCH_8;

		new_root = bonsai_alloc_node(bt, root_type, gfp);
		if (!new_root)
			return -ENOMEM;

		leaf = bonsai_node_at(bt, curr_idx);
		new_leaf = bonsai_node_at(bt, new_leaf_idx);
		new_root_idx = bonsai_node_idx(bt, new_root);

		if (!bt->is_u16) {
			new_root->b8.pivot[0] = leaf->l.pivot[leaf->l.meta.num_pivots - 1];
			new_root->b8.child_idx[0] = (u8)curr_idx;
			new_root->b8.child_idx[1] = (u8)new_leaf_idx;
			new_root->b8.meta.num_pivots = 1;
		} else {
			new_root->b16.pivot[0] = leaf->l.pivot[leaf->l.meta.num_pivots - 1];
			new_root->b16.child_idx[0] = curr_idx;
			new_root->b16.child_idx[1] = new_leaf_idx;
			new_root->b16.meta.num_pivots = 1;
		}
		new_root->m.tag_mask = insert_tag_mask;

		bt->root_idx = new_root_idx;
		bt->height = 2;
		bt->entry_count++;
		return 0;
	}

	/* 4. Propagate splits up the tree */
	insert_child_idx = new_leaf_idx;
	leaf = bonsai_node_at(bt, curr_idx);
	insert_pivot = leaf->l.pivot[leaf->l.meta.num_pivots - 1];

	for (d = depth - 1; d >= 0; d--) {
		u16 node_idx = path_idx[d];
		int slot = path_slot[d];
		union bonsai_node *node = bonsai_node_at(bt, node_idx);
		int max_slots = (node->m.node_type == BONSAI_TYPE_BRANCH_8) ?
				BONSAI_BRANCH_SLOTS_8 : BONSAI_BRANCH_SLOTS_16;

		if (node->m.num_pivots < max_slots - 1) {
			/* Node has space: insert and return */
			if (node->m.node_type == BONSAI_TYPE_BRANCH_8) {
				for (i = node->b8.meta.num_pivots; i > slot; i--) {
					node->b8.pivot[i] = node->b8.pivot[i - 1];
					node->b8.child_idx[i + 1] = node->b8.child_idx[i];
				}
				node->b8.pivot[slot] = insert_pivot;
				node->b8.child_idx[slot + 1] = (u8)insert_child_idx;
				node->b8.meta.num_pivots++;
			} else {
				for (i = node->b16.meta.num_pivots; i > slot; i--) {
					node->b16.pivot[i] = node->b16.pivot[i - 1];
					node->b16.child_idx[i + 1] = node->b16.child_idx[i];
				}
				node->b16.pivot[slot] = insert_pivot;
				node->b16.child_idx[slot + 1] = insert_child_idx;
				node->b16.meta.num_pivots++;
			}
			if ((last >> 60) & 0xF) {
				for (i = 0; i <= d; i++) {
					union bonsai_node *anc = bonsai_node_at(bt, path_idx[i]);

					if (anc)
						anc->m.tag_mask |= BIT((last >> 60) & 0xF);
				}
			}
			bt->entry_count++;
			return 0;
		}

		/* Node is full: split node into node and new_branch */
		union bonsai_node *new_branch;
		u16 new_branch_idx;
		int old_pivots = node->m.num_pivots;
		int total_pivots = old_pivots + 1;
		int mid = total_pivots / 2;
		int r_pivots = total_pivots - 1 - mid;
		u16 mask_node = 0, mask_new = 0;
		unsigned long sep_pivot;
		enum bonsai_node_type b_type = bt->is_u16
			? BONSAI_TYPE_BRANCH_16 : BONSAI_TYPE_BRANCH_8;

		new_branch = bonsai_alloc_node(bt, b_type, gfp);
		if (!new_branch)
			return -ENOMEM;

		node = bonsai_node_at(bt, node_idx);
		new_branch_idx = bonsai_node_idx(bt, new_branch);

		if (!bt->is_u16) {
			unsigned long temp_pivots[BONSAI_BRANCH_SLOTS_8];
			u8 temp_children[BONSAI_BRANCH_SLOTS_8 + 1];

			for (i = 0; i < slot; i++)
				temp_pivots[i] = node->b8.pivot[i];
			temp_pivots[slot] = insert_pivot;
			for (i = slot; i < old_pivots; i++)
				temp_pivots[i + 1] = node->b8.pivot[i];

			for (i = 0; i <= slot; i++)
				temp_children[i] = node->b8.child_idx[i];
			temp_children[slot + 1] = (u8)insert_child_idx;
			for (i = slot + 1; i <= old_pivots; i++)
				temp_children[i + 1] = node->b8.child_idx[i];

			sep_pivot = temp_pivots[mid];

			for (i = 0; i < mid; i++)
				node->b8.pivot[i] = temp_pivots[i];
			for (i = mid; i < BONSAI_BRANCH_SLOTS_8 - 1; i++)
				node->b8.pivot[i] = 0;

			for (i = 0; i <= mid; i++)
				node->b8.child_idx[i] = temp_children[i];
			for (i = mid + 1; i < BONSAI_BRANCH_SLOTS_8; i++)
				node->b8.child_idx[i] = 0;

			node->b8.meta.num_pivots = mid;

			for (i = 0; i < r_pivots; i++)
				new_branch->b8.pivot[i] = temp_pivots[mid + 1 + i];
			for (i = r_pivots; i < BONSAI_BRANCH_SLOTS_8 - 1; i++)
				new_branch->b8.pivot[i] = 0;

			for (i = 0; i <= r_pivots; i++)
				new_branch->b8.child_idx[i] = temp_children[mid + 1 + i];
			for (i = r_pivots + 1; i < BONSAI_BRANCH_SLOTS_8; i++)
				new_branch->b8.child_idx[i] = 0;

			new_branch->b8.meta.num_pivots = r_pivots;
		} else {
			unsigned long temp_pivots[BONSAI_BRANCH_SLOTS_16];
			u16 temp_children[BONSAI_BRANCH_SLOTS_16 + 1];

			for (i = 0; i < slot; i++)
				temp_pivots[i] = node->b16.pivot[i];
			temp_pivots[slot] = insert_pivot;
			for (i = slot; i < old_pivots; i++)
				temp_pivots[i + 1] = node->b16.pivot[i];

			for (i = 0; i <= slot; i++)
				temp_children[i] = node->b16.child_idx[i];
			temp_children[slot + 1] = insert_child_idx;
			for (i = slot + 1; i <= old_pivots; i++)
				temp_children[i + 1] = node->b16.child_idx[i];

			sep_pivot = temp_pivots[mid];

			for (i = 0; i < mid; i++)
				node->b16.pivot[i] = temp_pivots[i];
			for (i = mid; i < BONSAI_BRANCH_SLOTS_16 - 1; i++)
				node->b16.pivot[i] = 0;

			for (i = 0; i <= mid; i++)
				node->b16.child_idx[i] = temp_children[i];
			for (i = mid + 1; i < BONSAI_BRANCH_SLOTS_16; i++)
				node->b16.child_idx[i] = 0;

			node->b16.meta.num_pivots = mid;

			for (i = 0; i < r_pivots; i++)
				new_branch->b16.pivot[i] = temp_pivots[mid + 1 + i];
			for (i = r_pivots; i < BONSAI_BRANCH_SLOTS_16 - 1; i++)
				new_branch->b16.pivot[i] = 0;

			for (i = 0; i <= r_pivots; i++)
				new_branch->b16.child_idx[i] = temp_children[mid + 1 + i];
			for (i = r_pivots + 1; i < BONSAI_BRANCH_SLOTS_16; i++)
				new_branch->b16.child_idx[i] = 0;

			new_branch->b16.meta.num_pivots = r_pivots;
		}

		for (i = 0; i <= node->m.num_pivots; i++) {
			u16 cidx = !bt->is_u16 ? node->b8.child_idx[i] : node->b16.child_idx[i];
			union bonsai_node *c = bonsai_node_at(bt, cidx);

			if (c)
				mask_node |= c->m.tag_mask;
		}
		for (i = 0; i <= new_branch->m.num_pivots; i++) {
			u16 cidx = !bt->is_u16 ? new_branch->b8.child_idx[i] : new_branch->b16.child_idx[i];
			union bonsai_node *c = bonsai_node_at(bt, cidx);

			if (c)
				mask_new |= c->m.tag_mask;
		}
		node->m.tag_mask = mask_node;
		new_branch->m.tag_mask = mask_new;

		insert_child_idx = new_branch_idx;
		insert_pivot = sep_pivot;
	}

	/* Split reached above the root: allocate new root */
	union bonsai_node *new_root;
	u16 new_root_idx;
	enum bonsai_node_type root_type = bt->is_u16
		? BONSAI_TYPE_BRANCH_16 : BONSAI_TYPE_BRANCH_8;

	new_root = bonsai_alloc_node(bt, root_type, gfp);
	if (!new_root)
		return -ENOMEM;

	new_root_idx = bonsai_node_idx(bt, new_root);
	if (!bt->is_u16) {
		new_root->b8.pivot[0] = insert_pivot;
		new_root->b8.child_idx[0] = (u8)bt->root_idx;
		new_root->b8.child_idx[1] = (u8)insert_child_idx;
		new_root->b8.meta.num_pivots = 1;
	} else {
		new_root->b16.pivot[0] = insert_pivot;
		new_root->b16.child_idx[0] = bt->root_idx;
		new_root->b16.child_idx[1] = insert_child_idx;
		new_root->b16.meta.num_pivots = 1;
	}
	new_root->m.tag_mask = insert_tag_mask;
	if ((last >> 60) & 0xF)
		new_root->m.tag_mask |= BIT((last >> 60) & 0xF);

	bt->root_idx = new_root_idx;
	bt->height++;
	bt->entry_count++;
	return 0;
}
EXPORT_SYMBOL_GPL(bonsai_store_range);

int bonsai_store(struct bonsai_tree *bt, unsigned long index, void *val, gfp_t gfp)
{
	return bonsai_store_range(bt, index, index, val, gfp);
}
EXPORT_SYMBOL_GPL(bonsai_store);

struct bonsai_to_maple_ctx {
	struct maple_tree *mt;
	unsigned long prev_end;
	unsigned long prev_tag;
	bool is_first;
	gfp_t gfp;
	int err;
};

static void bonsai_to_maple_walk_node(const struct bonsai_tree *bt, u16 node_idx,
				      struct bonsai_to_maple_ctx *ctx)
{
	union bonsai_node *node;
	int i, num_children;

	if (!node_idx || ctx->err)
		return;

	node = bonsai_node_at(bt, node_idx);
	if (!node)
		return;

	if (node->m.node_type == BONSAI_TYPE_LEAF) {
		int count = node->l.meta.num_pivots;

		for (i = 0; i < count; i++) {
			unsigned long end = node->l.pivot[i];
			unsigned long tag = end & (0xFULL << 60);
			unsigned long start;
			void *val = node->l.slot[i];

			if (ctx->is_first || tag != ctx->prev_tag) {
				start = tag;
				ctx->prev_tag = tag;
				ctx->is_first = false;
			} else {
				start = ctx->prev_end + 1;
			}
			ctx->prev_end = end;

			if (val && start <= end) {
				ctx->err = mtree_store_range(ctx->mt, start, end, val, ctx->gfp);
				if (ctx->err)
					return;
			}
		}
		return;
	}

	num_children = node->m.num_pivots + 1;
	for (i = 0; i < num_children; i++) {
		u16 child_idx = (node->m.node_type == BONSAI_TYPE_BRANCH_8)
			? node->b8.child_idx[i]
			: node->b16.child_idx[i];

		if (child_idx)
			bonsai_to_maple_walk_node(bt, child_idx, ctx);
	}
}

int bonsai_to_maple(const struct bonsai_tree *bt, struct maple_tree *mt, gfp_t gfp)
{
	struct bonsai_to_maple_ctx ctx = {
		.mt = mt,
		.prev_end = 0,
		.prev_tag = 0,
		.is_first = true,
		.gfp = gfp,
		.err = 0,
	};

	if (!bt || !bt->num_node_slabs || !bt->root_idx || !mt)
		return -EINVAL;

	bonsai_to_maple_walk_node(bt, bt->root_idx, &ctx);
	return ctx.err;
}
EXPORT_SYMBOL_GPL(bonsai_to_maple);

int maple_to_bonsai(struct maple_tree *mt, struct bonsai_tree *bt, gfp_t gfp)
{
	MA_STATE(mas, mt, 0, 0);
	void *entry;
	int ret;

	bonsai_init(bt);

	mas_lock(&mas);
	mas_for_each(&mas, entry, ULONG_MAX) {
		ret = bonsai_store_range(bt, mas.index, mas.last, entry, gfp);
		if (ret) {
			mas_unlock(&mas);
			bonsai_destroy(bt);
			return ret;
		}
	}
	mas_unlock(&mas);
	bonsai_seal(bt);
	return 0;
}
EXPORT_SYMBOL_GPL(maple_to_bonsai);

struct bonsai_repot_ctx {
	struct bonsai_tree *new_bt;
	unsigned long prev_end;
	unsigned long prev_tag;
	bool is_first;
	gfp_t gfp;
	int err;
};

static void bonsai_repot_walk(const struct bonsai_tree *bt, u16 node_idx,
			      struct bonsai_repot_ctx *ctx)
{
	union bonsai_node *node;
	int i, num_children;

	if (!node_idx || ctx->err)
		return;

	node = bonsai_node_at(bt, node_idx);
	if (!node)
		return;

	if (node->m.node_type == BONSAI_TYPE_LEAF) {
		int count = node->l.meta.num_pivots;

		for (i = 0; i < count; i++) {
			unsigned long end = node->l.pivot[i];
			unsigned long tag = end & (0xFULL << 60);
			unsigned long start;
			void *val = node->l.slot[i];

			if (ctx->is_first || tag != ctx->prev_tag) {
				start = tag;
				ctx->prev_tag = tag;
				ctx->is_first = false;
			} else {
				start = ctx->prev_end + 1;
			}
			ctx->prev_end = end;

			if (val && start <= end) {
				ctx->err = bonsai_store_range(ctx->new_bt, start, end, val, ctx->gfp);
				if (ctx->err)
					return;
			}
		}
		return;
	}

	num_children = node->m.num_pivots + 1;
	for (i = 0; i < num_children; i++) {
		u16 child_idx = (node->m.node_type == BONSAI_TYPE_BRANCH_8)
			? node->b8.child_idx[i]
			: node->b16.child_idx[i];

		if (child_idx)
			bonsai_repot_walk(bt, child_idx, ctx);
	}
}

int bonsai_repot_to_u16(struct bonsai_tree *bt, gfp_t gfp)
{
	struct bonsai_tree new_bt;
	struct bonsai_repot_ctx ctx;
	int i;

	if (!bt || bt->is_u16 || !bt->root_idx)
		return 0;

	bonsai_init_hint(&new_bt, bt->entry_count ? bt->entry_count : 2500, gfp);
	new_bt.is_u16 = true;

	new_bt.val_bytes_used = bt->val_bytes_used;

	ctx.new_bt = &new_bt;
	ctx.prev_end = 0;
	ctx.prev_tag = 0;
	ctx.is_first = true;
	ctx.gfp = gfp;
	ctx.err = 0;

	bonsai_repot_walk(bt, bt->root_idx, &ctx);
	if (ctx.err) {
		bonsai_destroy(&new_bt);
		return ctx.err;
	}

	/* Free old node slabs */
	for (i = 0; i < bt->num_node_slabs; i++) {
		kfree(bt->node_slabs[i]);
		bt->node_slabs[i] = NULL;
	}
	if (bt->node_slabs != bt->inline_slabs)
		kfree(bt->node_slabs);

	/* Transfer new tree state into bt */
	if (new_bt.node_slabs != new_bt.inline_slabs) {
		bt->node_slabs = new_bt.node_slabs;
		bt->cap_node_slabs = new_bt.cap_node_slabs;
		new_bt.node_slabs = new_bt.inline_slabs;
	} else {
		bt->inline_slabs[0] = new_bt.inline_slabs[0];
		bt->inline_slabs[1] = new_bt.inline_slabs[1];
		bt->node_slabs = bt->inline_slabs;
		bt->cap_node_slabs = 2;
		new_bt.inline_slabs[0] = NULL;
		new_bt.inline_slabs[1] = NULL;
	}
	bt->num_node_slabs = new_bt.num_node_slabs;
	bt->slab0_cap_nodes = new_bt.slab0_cap_nodes;
	bt->height = new_bt.height;
	bt->root_idx = new_bt.root_idx;
	bt->is_u16 = true;
	bt->node_count = new_bt.node_count;
	bt->entry_count = new_bt.entry_count;
	bt->cur_data_slab = new_bt.cur_data_slab;
	bt->data_tail_off = new_bt.data_tail_off;

	return 0;
}
EXPORT_SYMBOL_GPL(bonsai_repot_to_u16);
