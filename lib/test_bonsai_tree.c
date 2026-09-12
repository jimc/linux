// SPDX-License-Identifier: GPL-2.0+
/*
 * Micro-benchmark: Bonsai Tree vs Maple Tree vs Binary Search
 *
 * Measures:
 * 0. Memory footprint (bytes allocated per interval count)
 * 1. Build / Ingestion throughput
 * 2. Lookup latency (Sequential & Random hits, ns/op)
 */

#define pr_fmt(fmt) "test_bonsai: " fmt

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/ktime.h>
#include <linux/slab.h>
#include <linux/random.h>
#include <linux/bsearch.h>
#include <linux/compiler.h>
#include <linux/bonsai_tree.h>
#include <linux/maple_tree.h>
#include <linux/dynamic_debug.h>
#include <linux/debugfs.h>
#include <linux/seq_file.h>
#include <linux/extable.h>
#include <linux/jump_label.h>
#include <linux/tracepoint.h>
#include <linux/kallsyms.h>
#include <linux/uaccess.h>

static bool do_stress = true;
static bool do_live = true;
static bool do_bench;
static unsigned int max_scale = 16384;
static unsigned int num_lookups = 1000000;

DEFINE_STATIC_KEY_FALSE(test_bonsai_key);

static noinline void test_bonsai_dummy_branch(void)
{
	if (static_branch_unlikely(&test_bonsai_key))
		pr_debug("dummy branch taken\n");
}

struct flat_interval {
	unsigned long start;
	unsigned long end;
	void *val;
};

static int cmp_flat_interval(const void *key, const void *elt)
{
	unsigned long addr = *(const unsigned long *)key;
	const struct flat_interval *inv = elt;

	if (addr < inv->start)
		return -1;
	if (addr > inv->end)
		return 1;
	return 0;
}

static void *bsearch_lookup(struct flat_interval *table, size_t nr, unsigned long key)
{
	struct flat_interval *res;

	res = bsearch(&key, table, nr, sizeof(*table), cmp_flat_interval);
	return res ? res->val : NULL;
}

struct bench_run {
	u64 build_ns;
	u64 teardown_ns;
	u64 seq_ns;
	u64 rnd_ns;
	size_t bytes;
	unsigned int node_count;
	unsigned int height;
};

#define DEFINE_TREE_BENCH(name, type, init_stmt, store_stmt, seal_stmt,		\
			  seq_lookup, rnd_lookup, destroy_stmt, post_seal)		\
static noinline void bench_##name(struct flat_interval *flat_table,			\
				  unsigned long *rnd_keys,				\
				  unsigned int num_intervals,				\
				  struct bench_run *res)				\
{											\
	type *tree;									\
	ktime_t t0, t1;									\
	unsigned int i, step = 16;							\
	void *sink = NULL;								\
											\
	tree = kzalloc(sizeof(*tree), GFP_KERNEL);					\
	if (!tree)									\
		return;									\
											\
	init_stmt;									\
	t0 = ktime_get();								\
	for (i = 0; i < num_intervals; i++) {						\
		unsigned long start = flat_table[i].start;				\
		unsigned long end = flat_table[i].end;					\
		void *val = flat_table[i].val;						\
											\
		store_stmt;								\
	}										\
	seal_stmt;									\
	t1 = ktime_get();								\
	res->build_ns = ktime_to_ns(ktime_sub(t1, t0));					\
	post_seal;									\
											\
	t0 = ktime_get();								\
	for (i = 0; i < num_lookups; i++) {						\
		unsigned long key = (i % num_intervals) * step + 4;			\
											\
		sink = seq_lookup;							\
		OPTIMIZER_HIDE_VAR(sink);						\
	}										\
	t1 = ktime_get();								\
	res->seq_ns = ktime_to_ns(ktime_sub(t1, t0));					\
											\
	t0 = ktime_get();								\
	for (i = 0; i < num_lookups; i++) {						\
		sink = rnd_lookup;							\
		OPTIMIZER_HIDE_VAR(sink);						\
	}										\
	t1 = ktime_get();								\
	res->rnd_ns = ktime_to_ns(ktime_sub(t1, t0));					\
											\
	t0 = ktime_get();								\
	destroy_stmt;									\
	t1 = ktime_get();								\
	res->teardown_ns = ktime_to_ns(ktime_sub(t1, t0));				\
	kfree(tree);									\
}

static void bonsai_bench_init(struct bonsai_tree *tree, unsigned int num_intervals)
{
	bonsai_init(tree);
	bonsai_init_hint(tree, num_intervals, GFP_KERNEL);
}

static void bonsai_bench_post(struct bonsai_tree *tree, struct bench_run *res)
{
	res->bytes = tree->node_count * BONSAI_NODE_SIZE;
	res->node_count = tree->node_count;
	res->height = tree->height;
}

static void maple_bench_post(unsigned int num_intervals, struct bench_run *res)
{
	res->bytes = (num_intervals / 10 + 1) * 256;
	res->node_count = 0;
	res->height = 0;
}

DEFINE_TREE_BENCH(bonsai, struct bonsai_tree,
		  bonsai_bench_init(tree, num_intervals),
		  bonsai_store_range(tree, start, end, val, GFP_KERNEL),
		  bonsai_seal(tree),
		  bonsai_lookup(tree, key),
		  bonsai_lookup(tree, rnd_keys[i & 1023]),
		  bonsai_destroy(tree),
		  bonsai_bench_post(tree, res))

static void maple_bench_seal(void)
{
}

DEFINE_TREE_BENCH(maple, struct maple_tree,
		  mt_init_flags(tree, 0),
		  mtree_store_range(tree, start, end, val, GFP_KERNEL),
		  maple_bench_seal(),
		  mtree_load(tree, key),
		  mtree_load(tree, rnd_keys[i & 1023]),
		  mtree_destroy(tree),
		  maple_bench_post(num_intervals, res))

static void benchmark_scale(unsigned int num_intervals)
{
	struct flat_interval *flat_table;
	struct bench_run bonsai_res = {}, maple_res = {};
	ktime_t t0, t1;
	u64 bsearch_seq_ns, bsearch_rnd_ns;
	unsigned long *rnd_keys;
	unsigned int i, step = 16;
	void *sink = NULL;
	size_t flat_bytes;

	flat_table = kmalloc_array(num_intervals, sizeof(*flat_table), GFP_KERNEL);
	rnd_keys = kmalloc_array(1024, sizeof(*rnd_keys), GFP_KERNEL);
	if (!flat_table || !rnd_keys) {
		kfree(flat_table);
		kfree(rnd_keys);
		pr_err("failed to allocate test buffers for N=%u\n", num_intervals);
		return;
	}

	for (i = 0; i < num_intervals; i++) {
		flat_table[i].start = (unsigned long)i * step;
		flat_table[i].end = flat_table[i].start + step - 1;
		flat_table[i].val = (void *)(unsigned long)(i + 0x1000);
	}
	for (i = 0; i < 1024; i++) {
		unsigned int idx = get_random_u32_below(num_intervals);

		rnd_keys[i] = flat_table[idx].start + get_random_u32_below(step);
	}

	flat_bytes = num_intervals * sizeof(struct flat_interval);

	/* 0. Benchmark Maple & Bonsai Trees */
	bench_maple(flat_table, rnd_keys, num_intervals, &maple_res);
	bench_bonsai(flat_table, rnd_keys, num_intervals, &bonsai_res);

	/* 1. Sequential Bsearch Lookup */
	t0 = ktime_get();
	for (i = 0; i < num_lookups; i++) {
		unsigned long key = (i % num_intervals) * step + 4;

		sink = bsearch_lookup(flat_table, num_intervals, key);
		OPTIMIZER_HIDE_VAR(sink);
	}
	t1 = ktime_get();
	bsearch_seq_ns = ktime_to_ns(ktime_sub(t1, t0));

	/* 2. Random Bsearch Lookup */
	t0 = ktime_get();
	for (i = 0; i < num_lookups; i++) {
		sink = bsearch_lookup(flat_table, num_intervals, rnd_keys[i & 1023]);
		OPTIMIZER_HIDE_VAR(sink);
	}
	t1 = ktime_get();
	bsearch_rnd_ns = ktime_to_ns(ktime_sub(t1, t0));

	{
		unsigned int lookups = num_lookups ? num_lookups : 1;

		pr_info("=== Benchmark N = %5u intervals (%u lookups) ===\n",
			num_intervals, num_lookups);
		pr_info("  Memory   : Flat=%zu B | Maple=~%zu B | Bonsai=%zu B (nodes=%u, h=%u)\n",
			flat_bytes, maple_res.bytes, bonsai_res.bytes,
			bonsai_res.node_count, bonsai_res.height);
		pr_info("  Build    : Maple=%llu us | Bonsai=%llu us\n",
			maple_res.build_ns / 1000, bonsai_res.build_ns / 1000);
		pr_info("  Teardown : Maple=%llu ns | Bonsai=%llu ns\n",
			maple_res.teardown_ns, bonsai_res.teardown_ns);
		pr_info("  Seq Look : BSearch=%llu ns/op | Maple=%llu ns/op | Bonsai=%llu ns/op\n",
			bsearch_seq_ns / lookups,
			maple_res.seq_ns / lookups,
			bonsai_res.seq_ns / lookups);
		pr_info("  Rnd Look : BSearch=%llu ns/op | Maple=%llu ns/op | Bonsai=%llu ns/op\n",
			bsearch_rnd_ns / lookups,
			maple_res.rnd_ns / lookups,
			bonsai_res.rnd_ns / lookups);
	}

	kfree(flat_table);
	kfree(rnd_keys);
}

static int test_bonsai_invalidation(void)
{
	struct bonsai_tree *bt;
	void *res;
	int ret, errs = 0;

	bt = kzalloc_obj(*bt, GFP_KERNEL);
	if (!bt)
		return -ENOMEM;

	bonsai_init(bt);
	bonsai_store_range(bt, 100, 199, (void *)0x1111, GFP_KERNEL);
	bonsai_store_range(bt, 200, 299, (void *)0x2222, GFP_KERNEL);
	bonsai_store_range(bt, 300, 399, (void *)0x3333, GFP_KERNEL);

	res = bonsai_lookup(bt, 250);
	if (res != (void *)0x2222) {
		pr_err("invalidation test: lookup before failed (%p)\n", res);
		errs++;
	}

	ret = bonsai_invalidate(bt, 250);
	if (ret) {
		pr_err("invalidation test: valid invalidate failed (%d)\n", ret);
		errs++;
	}

	res = bonsai_lookup(bt, 250);
	if (res) {
		pr_err("invalidation test: lookup after failed (%p)\n", res);
		errs++;
	}

	/* Double invalidation should return -EALREADY */
	ret = bonsai_invalidate(bt, 250);
	if (ret != -EALREADY) {
		pr_err("invalidation test: double invalidate expected -EALREADY, got %d\n", ret);
		errs++;
	}

	/* Out of bounds invalidation should return -ENOENT */
	ret = bonsai_invalidate(bt, 500);
	if (ret != -ENOENT) {
		pr_err("invalidation test: oob invalidate expected -ENOENT, got %d\n", ret);
		errs++;
	}

	res = bonsai_lookup(bt, 150);
	if (res != (void *)0x1111) {
		pr_err("invalidation test: adjacent slot 1 corrupted (%p)\n", res);
		errs++;
	}

	res = bonsai_lookup(bt, 350);
	if (res != (void *)0x3333) {
		pr_err("invalidation test: adjacent slot 3 corrupted (%p)\n", res);
		errs++;
	}

	bonsai_destroy(bt);
	kfree(bt);

	if (errs) {
		pr_err("invalidation test: FAIL (%d errors)\n", errs);
		return -EINVAL;
	}

	pr_info("invalidation test: PASS\n");
	return 0;
}

static int test_bonsai_tagged_multilevel(void)
{
	struct bonsai_tree *bt;
	unsigned int i, errs = 0;
	unsigned int num_mods = 50, num_files = 500, num_funcs = 5000;
	unsigned int total_descs = 50000;
	unsigned int descs_per_mod = total_descs / num_mods;
	unsigned int descs_per_file = total_descs / num_files;
	unsigned int descs_per_func = total_descs / num_funcs;

	bt = kzalloc_obj(*bt, GFP_KERNEL);
	if (!bt)
		return -ENOMEM;

	bonsai_init(bt);
	bonsai_init_hint(bt, num_mods + num_files + num_funcs, GFP_KERNEL);

	/* 0. Stream monotonic mods (tag 1) */
	for (i = 0; i < num_mods; i++) {
		unsigned long s = (1ULL << 60) | (i * descs_per_mod);
		unsigned long e = (1ULL << 60) | ((i + 1) * descs_per_mod - 1);
		void *val = (void *)(unsigned long)(0x10000 + i);

		bonsai_store_range(bt, s, e, val, GFP_KERNEL);
	}

	/* 1. Stream monotonic files (tag 2) */
	for (i = 0; i < num_files; i++) {
		unsigned long s = (2ULL << 60) | (i * descs_per_file);
		unsigned long e = (2ULL << 60) | ((i + 1) * descs_per_file - 1);
		void *val = (void *)(unsigned long)(0x20000 + i);

		bonsai_store_range(bt, s, e, val, GFP_KERNEL);
	}

	/* 2. Stream monotonic funcs (tag 3) */
	for (i = 0; i < num_funcs; i++) {
		unsigned long s = (3ULL << 60) | (i * descs_per_func);
		unsigned long e = (3ULL << 60) | ((i + 1) * descs_per_func - 1);
		void *val = (void *)(unsigned long)(0x30000 + i);

		bonsai_store_range(bt, s, e, val, GFP_KERNEL);
	}

	bonsai_seal(bt);

	if (!bonsai_verify_crc(bt)) {
		pr_err("tagged scale test: bonsai_verify_crc() failed\n");
		errs++;
	}

	/* Verify tree height >= 3 (deep multi-level tree at scale) */
	if (bt->height < 3) {
		pr_err("tagged scale test: expected height >= 3, got %u\n", bt->height);
		errs++;
	}

	/* 3. Probe across all items and tags */
	for (i = 0; i < 2000; i++) {
		unsigned long addr = get_random_u32_below(total_descs);
		unsigned int exp_mod_idx = addr / descs_per_mod;
		unsigned int exp_file_idx = addr / descs_per_file;
		unsigned int exp_func_idx = addr / descs_per_func;
		void *exp_mod = (void *)(unsigned long)(0x10000 + exp_mod_idx);
		void *exp_file = (void *)(unsigned long)(0x20000 + exp_file_idx);
		void *exp_func = (void *)(unsigned long)(0x30000 + exp_func_idx);

		void *m = bonsai_lookup(bt, (1ULL << 60) | addr);
		void *f = bonsai_lookup(bt, (2ULL << 60) | addr);
		void *fn = bonsai_lookup(bt, (3ULL << 60) | addr);
		void *unused = bonsai_lookup(bt, (4ULL << 60) | addr);

		if (m != exp_mod) {
			if (errs < 5)
				pr_err("tagged scale: mod mismatch at %lu: got %p exp %p\n",
				       addr, m, exp_mod);
			errs++;
		}
		if (f != exp_file) {
			if (errs < 5)
				pr_err("tagged scale: file mismatch at %lu: got %p exp %p\n",
				       addr, f, exp_file);
			errs++;
		}
		if (fn != exp_func) {
			if (errs < 5)
				pr_err("tagged scale: func mismatch at %lu: got %p exp %p\n",
				       addr, fn, exp_func);
			errs++;
		}
		if (unused != NULL) {
			if (errs < 5)
				pr_err("tagged scale: unused tag 4 returned non-NULL (%p)\n",
				       unused);
			errs++;
		}
	}

	bonsai_destroy(bt);
	kfree(bt);

	if (errs) {
		pr_err("tagged scale multilevel test: FAIL (%u errors)\n", errs);
		return -EINVAL;
	}

	pr_info("tagged scale multilevel test (5550 intervals, height=%u): PASS\n",
		bt->height);
	return 0;
}

static int test_bonsai_maple_stress_equivalence(unsigned int num_intervals)
{
	struct flat_interval *flat_table;
	struct bonsai_tree *bt, *bt_unhinted;
	struct maple_tree mt;
	unsigned int i, step = 16, mismatches = 0;

	flat_table = kmalloc_array(num_intervals, sizeof(*flat_table), GFP_KERNEL);
	bt = kzalloc_obj(*bt, GFP_KERNEL);
	bt_unhinted = kzalloc_obj(*bt_unhinted, GFP_KERNEL);
	if (!flat_table || !bt || !bt_unhinted) {
		kfree(flat_table);
		kfree(bt);
		kfree(bt_unhinted);
		return -ENOMEM;
	}

	bonsai_init(bt);
	bonsai_init_hint(bt, num_intervals, GFP_KERNEL);
	bonsai_init(bt_unhinted);
	mt_init_flags(&mt, 0);

	for (i = 0; i < num_intervals; i++) {
		flat_table[i].start = (unsigned long)i * step;
		flat_table[i].end = flat_table[i].start + step - 1;
		flat_table[i].val = (void *)(unsigned long)(i + 0x1000);

		bonsai_store_range(bt, flat_table[i].start, flat_table[i].end,
				   flat_table[i].val, GFP_KERNEL);
		bonsai_store_range(bt_unhinted, flat_table[i].start,
				   flat_table[i].end, flat_table[i].val,
				   GFP_KERNEL);
		mtree_store_range(&mt, flat_table[i].start, flat_table[i].end,
				  flat_table[i].val, GFP_KERNEL);
	}

	bonsai_seal(bt);

	if (!bonsai_verify_crc(bt)) {
		pr_err("maple stress test: bonsai_verify_crc() failed\n");
		mismatches++;
	}

	/* 0. Exhaustive Boundary Cross-Validation */
	for (i = 0; i < num_intervals; i++) {
		unsigned long s = flat_table[i].start;
		unsigned long e = flat_table[i].end;
		unsigned long m = s + (step / 2);
		void *expected = flat_table[i].val;
		void *b_s, *b_e, *b_m;
		void *m_s, *m_e, *m_m;
		void *u_m;

		b_s = bonsai_lookup(bt, s);
		b_e = bonsai_lookup(bt, e);
		b_m = bonsai_lookup(bt, m);

		m_s = mtree_load(&mt, s);
		m_e = mtree_load(&mt, e);
		m_m = mtree_load(&mt, m);

		u_m = bonsai_lookup(bt_unhinted, m);

		if (b_s != expected || b_e != expected || b_m != expected ||
		    m_s != expected || m_e != expected || m_m != expected ||
		    u_m != expected) {
			mismatches++;
			if (mismatches <= 5)
				pr_err("boundary mismatch slot %u: exp=%p bs=%p ms=%p bm=%p mm=%p be=%p me=%p\n",
				       i, expected, b_s, m_s, b_m, m_m, b_e, m_e);
		}
	}

	/* 1. High-Density Randomized Probe Stress */
	{
		unsigned int num_probes = min(25000U, max(1000U, num_intervals * 10));

		for (i = 0; i < num_probes; i++) {
			unsigned long key = get_random_u32_below(num_intervals * step);
			void *b_val = bonsai_lookup(bt, key);
			void *m_val = mtree_load(&mt, key);
			void *u_val = bonsai_lookup(bt_unhinted, key);
			void *f_val = bsearch_lookup(flat_table, num_intervals, key);

			if (b_val != m_val || b_val != u_val || b_val != f_val) {
				mismatches++;
				if (mismatches <= 5)
					pr_err("rnd mismatch key %lu: b=%p m=%p u=%p f=%p\n",
					       key, b_val, m_val, u_val, f_val);
			}
		}
	}

	/* 2. Invalidation & Erasure Equivalence (every 4th item) */
	for (i = 0; i < num_intervals; i += 4) {
		bonsai_invalidate(bt_unhinted, flat_table[i].start);
		mtree_store_range(&mt, flat_table[i].start, flat_table[i].end,
				  NULL, GFP_KERNEL);
	}

	for (i = 0; i < num_intervals; i++) {
		unsigned long m = flat_table[i].start + (step / 2);
		void *b_val = bonsai_lookup(bt_unhinted, m);
		void *m_val = mtree_load(&mt, m);

		if (i % 4 == 0) {
			if (b_val || m_val) {
				mismatches++;
				if (mismatches <= 5)
					pr_err("inval mismatch slot %u: b=%p m=%p (expected NULL)\n",
					       i, b_val, m_val);
			}
		} else {
			if (b_val != flat_table[i].val || m_val != flat_table[i].val) {
				mismatches++;
				if (mismatches <= 5)
					pr_err("survivor mismatch slot %u: b=%p m=%p exp=%p\n",
					       i, b_val, m_val, flat_table[i].val);
			}
		}
	}

	/* 3. Re-insertion & Mutation Stress */
	for (i = 0; i < num_intervals; i += 4) {
		void *new_val = (void *)(unsigned long)(i + 0x5000);

		bonsai_store_range(bt_unhinted, flat_table[i].start,
				   flat_table[i].end, new_val, GFP_KERNEL);
		mtree_store_range(&mt, flat_table[i].start, flat_table[i].end,
				  new_val, GFP_KERNEL);
	}

	for (i = 0; i < num_intervals; i += 4) {
		unsigned long m = flat_table[i].start + (step / 2);
		void *expected = (void *)(unsigned long)(i + 0x5000);
		void *b_val = bonsai_lookup(bt_unhinted, m);
		void *m_val = mtree_load(&mt, m);

		if (b_val != expected || m_val != expected) {
			mismatches++;
			if (mismatches <= 5)
				pr_err("re-insert mismatch slot %u: b=%p m=%p exp=%p\n",
				       i, b_val, m_val, expected);
		}
	}

	bonsai_destroy(bt);
	bonsai_destroy(bt_unhinted);
	kfree(bt);
	kfree(bt_unhinted);
	mtree_destroy(&mt);
	kfree(flat_table);

	pr_info("  Stress/Validation N = %5u intervals : %s (mismatches=%u)\n",
		num_intervals, mismatches ? "FAIL" : "PASS", mismatches);

	return mismatches ? -EINVAL : 0;
}

static int test_bonsai_clone(void)
{
	struct bonsai_tree *orig, *clone;
	unsigned int i, errs = 0;

	orig = kzalloc_obj(*orig, GFP_KERNEL);
	clone = kzalloc_obj(*clone, GFP_KERNEL);
	if (!orig || !clone) {
		kfree(orig);
		kfree(clone);
		return -ENOMEM;
	}

	bonsai_init(orig);
	bonsai_init_hint(orig, 50, GFP_KERNEL);

	for (i = 0; i < 50; i++) {
		unsigned long s = (unsigned long)i * 10;
		unsigned long e = s + 9;
		void *val = (void *)(unsigned long)(0x1000 + i);

		bonsai_store_range(orig, s, e, val, GFP_KERNEL);
	}
	const char *str = bonsai_copy_string_pool(orig, "unified_bi_directional_payload", 31, GFP_KERNEL);
	if (!str || strcmp(str, "unified_bi_directional_payload") != 0) {
		pr_err("bonsai clone test: bonsai_copy_string_pool() failed\n");
		errs++;
	}
	bonsai_seal(orig);

	if (!bonsai_verify_crc(orig)) {
		pr_err("bonsai clone test: bonsai_verify_crc(orig) failed\n");
		errs++;
	}

	if (bonsai_clone(orig, clone, GFP_KERNEL)) {
		pr_err("bonsai clone test: bonsai_clone() returned error\n");
		errs++;
	}

	if (!bonsai_verify_crc(clone)) {
		pr_err("bonsai clone test: bonsai_verify_crc(clone) failed\n");
		errs++;
	}

	if (orig->seal_crc != clone->seal_crc || !orig->seal_crc) {
		pr_err("bonsai clone test: seal_crc mismatch (orig=0x%08x clone=0x%08x)\n",
		       orig->seal_crc, clone->seal_crc);
		errs++;
	}

	if (clone->val_bytes_used != orig->val_bytes_used || !clone->val_bytes_used) {
		pr_err("bonsai clone test: val_bytes_used mismatch (orig=%u clone=%u)\n",
		       orig->val_bytes_used, clone->val_bytes_used);
		errs++;
	}

	const char *clone_str = (const char *)clone->node_slabs[clone->cur_data_slab] + clone->data_tail_off;
	if (strcmp(clone_str, "unified_bi_directional_payload") != 0) {
		pr_err("bonsai clone test: cloned string content mismatch (%s)\n", clone_str);
		errs++;
	}

	/* Negative corruption check */
	if (clone->num_node_slabs && clone->node_slabs[0]) {
		u8 *byte = (u8 *)clone->node_slabs[0] + 16;

		*byte ^= 0xff;
		if (bonsai_verify_crc(clone)) {
			pr_err("bonsai clone test: corruption undetected by bonsai_verify_crc()\n");
			errs++;
		}
		*byte ^= 0xff;
		if (!bonsai_verify_crc(clone)) {
			pr_err("bonsai clone test: restore failed bonsai_verify_crc()\n");
			errs++;
		}
	}

	if (clone->node_count != orig->node_count || clone->height != orig->height) {
		pr_err("bonsai clone test: structure mismatch (orig n=%u,h=%u | clone n=%u,h=%u)\n",
		       orig->node_count, orig->height, clone->node_count, clone->height);
		errs++;
	}

	for (i = 0; i < 50; i++) {
		unsigned long key = i * 10 + 4;
		void *exp = (void *)(unsigned long)(0x1000 + i);
		void *c_val = bonsai_lookup(clone, key);
		void *o_val = bonsai_lookup(orig, key);

		if (c_val != exp || o_val != exp) {
			if (errs < 5)
				pr_err("bonsai clone test: lookup mismatch key %lu: orig=%p clone=%p exp=%p\n",
				       key, o_val, c_val, exp);
			errs++;
		}
	}

	bonsai_destroy(orig);
	bonsai_destroy(clone);
	kfree(orig);
	kfree(clone);

	if (errs) {
		pr_err("bonsai clone test: FAIL (%u errors)\n", errs);
		return -EINVAL;
	}
	pr_info("bonsai clone test: PASS\n");
	return 0;
}

static int test_bonsai_maple_bridge(void)
{
	struct bonsai_tree *bt1, *bt2;
	struct maple_tree mt;
	unsigned int i, errs = 0;
	unsigned int num_intervals = 150;

	bt1 = kzalloc_obj(*bt1, GFP_KERNEL);
	bt2 = kzalloc_obj(*bt2, GFP_KERNEL);
	if (!bt1 || !bt2) {
		kfree(bt1);
		kfree(bt2);
		return -ENOMEM;
	}

	bonsai_init(bt1);
	bonsai_init_hint(bt1, num_intervals, GFP_KERNEL);
	mt_init_flags(&mt, 0);

	for (i = 0; i < num_intervals; i++) {
		unsigned long s = (unsigned long)i * 16;
		unsigned long e = s + 15;
		void *val = (void *)(unsigned long)(0x2000 + i);

		bonsai_store_range(bt1, s, e, val, GFP_KERNEL);
	}
	bonsai_seal(bt1);

	if (!bonsai_verify_crc(bt1)) {
		pr_err("maple bridge test: bonsai_verify_crc(bt1) failed\n");
		errs++;
	}

	if (bonsai_to_maple(bt1, &mt, GFP_KERNEL)) {
		pr_err("maple bridge test: bonsai_to_maple failed\n");
		errs++;
	}

	if (maple_to_bonsai(&mt, bt2, GFP_KERNEL)) {
		pr_err("maple bridge test: maple_to_bonsai failed\n");
		errs++;
	}

	if (!bonsai_verify_crc(bt2)) {
		pr_err("maple bridge test: bonsai_verify_crc(bt2) failed\n");
		errs++;
	}

	for (i = 0; i < num_intervals; i++) {
		unsigned long s = i * 16;
		unsigned long m = s + 8;
		unsigned long e = s + 15;
		void *exp = (void *)(unsigned long)(0x2000 + i);

		void *b1_s = bonsai_lookup(bt1, s);
		void *m_s = mtree_load(&mt, s);
		void *b2_s = bonsai_lookup(bt2, s);

		void *b1_m = bonsai_lookup(bt1, m);
		void *m_m = mtree_load(&mt, m);
		void *b2_m = bonsai_lookup(bt2, m);

		void *b1_e = bonsai_lookup(bt1, e);
		void *m_e = mtree_load(&mt, e);
		void *b2_e = bonsai_lookup(bt2, e);

		if (b1_s != exp || m_s != exp || b2_s != exp ||
		    b1_m != exp || m_m != exp || b2_m != exp ||
		    b1_e != exp || m_e != exp || b2_e != exp) {
			if (errs < 5)
				pr_err("maple bridge test: mismatch slot %u: exp=%p b1=%p m=%p b2=%p\n",
				       i, exp, b1_m, m_m, b2_m);
			errs++;
		}
	}

	bonsai_destroy(bt1);
	bonsai_destroy(bt2);
	mtree_destroy(&mt);
	kfree(bt1);
	kfree(bt2);

	if (errs) {
		pr_err("maple bridge test: FAIL (%u errors)\n", errs);
		return -EINVAL;
	}
	pr_info("maple bridge test: PASS\n");
	return 0;
}

static int test_bonsai_live_dyndbg(void)
{
	struct bonsai_tree bt_live, bt_repot;
	struct maple_tree mt_live;
	struct _ddebug *start_descs = NULL;
	size_t num_descs = 0, i;
	int ret, errs = 0;

	bonsai_init(&bt_live);
	bonsai_init(&bt_repot);
	mt_init_flags(&mt_live, 0);

	ret = ddebug_export_builtin_site_map(&bt_live, &mt_live, &start_descs, &num_descs);
	if (ret || !bt_live.root_idx || !start_descs || !num_descs) {
		pr_info("live dyndbg sites test: dyndbg sites not available or empty (ret=%d)\n", ret);
		bonsai_destroy(&bt_live);
		mtree_destroy(&mt_live);
		return 0;
	}

	pr_info("live dyndbg sites test: testing against %zu descriptors (tree nodes=%u, height=%u)\n",
		num_descs, bt_live.node_count, bt_live.height);

	if (!bonsai_verify_crc(&bt_live)) {
		pr_err("live dyndbg sites test: bt_live bonsai_verify_crc failed (crc=0x%08x)\n",
		       bt_live.seal_crc);
		errs++;
	}

	ret = maple_to_bonsai(&mt_live, &bt_repot, GFP_KERNEL);
	if (ret) {
		pr_err("live dyndbg sites test: maple_to_bonsai failed (%d)\n", ret);
		errs++;
	}

	if (!bonsai_verify_crc(&bt_repot)) {
		pr_err("live dyndbg sites test: bt_repot bonsai_verify_crc failed (crc=0x%08x)\n",
		       bt_repot.seal_crc);
		errs++;
	}

	/* Cross-validate every single live descriptor */
	for (i = 0; i < num_descs; i++) {
		struct _ddebug *dp = &start_descs[i];
		unsigned long addr = (unsigned long)dp & 0x0FFFFFFFFFFFFFFFULL;
		unsigned long mod_key = (1ULL << 60) | addr;
		unsigned long file_key = (2ULL << 60) | addr;
		unsigned long func_key = (3ULL << 60) | addr;

		void *b_mod = bonsai_lookup(&bt_live, mod_key);
		void *m_mod = mtree_load(&mt_live, mod_key);
		void *r_mod = bonsai_lookup(&bt_repot, mod_key);

		void *b_file = bonsai_lookup(&bt_live, file_key);
		void *m_file = mtree_load(&mt_live, file_key);
		void *r_file = bonsai_lookup(&bt_repot, file_key);

		void *b_func = bonsai_lookup(&bt_live, func_key);
		void *m_func = mtree_load(&mt_live, func_key);
		void *r_func = bonsai_lookup(&bt_repot, func_key);

		if (b_mod != m_mod || b_mod != r_mod || !b_mod) {
			if (errs < 5)
				pr_err("live dyndbg test: mod mismatch at desc %zu: b=%p m=%p r=%p\n",
				       i, b_mod, m_mod, r_mod);
			errs++;
		}
		if (b_file != m_file || b_file != r_file || !b_file) {
			if (errs < 5)
				pr_err("live dyndbg test: file mismatch at desc %zu: b=%p m=%p r=%p\n",
				       i, b_file, m_file, r_file);
			errs++;
		}
		if (b_func != m_func || b_func != r_func || !b_func) {
			if (errs < 5)
				pr_err("live dyndbg test: func mismatch at desc %zu: b=%p m=%p r=%p\n",
				       i, b_func, m_func, r_func);
			errs++;
		}
	}

	bonsai_destroy(&bt_live);
	bonsai_destroy(&bt_repot);
	mtree_destroy(&mt_live);

	if (errs) {
		pr_err("live dyndbg sites test: FAIL (%d errors over %zu descs)\n", errs, num_descs);
		return -EINVAL;
	}

	pr_info("live dyndbg sites test (%zu descs): PASS\n", num_descs);
	return 0;
}

#ifndef ARCH_HAS_RELATIVE_EXTABLE
#define ex_to_insn_test(x)	((x)->insn)
#else
static inline unsigned long ex_to_insn_test(const struct exception_table_entry *x)
{
	return (unsigned long)&x->insn + x->insn;
}
#endif

static int test_bonsai_live_extable(void)
{
	struct bonsai_tree *bt = NULL;
	const struct exception_table_entry *start = NULL;
	size_t count = 0, i, errs = 0;
	int ret;

	ret = extable_export_bonsai_tree(&bt, &start, &count);
	if (ret || !bt || !bt->root_idx || !start || !count) {
		pr_err("live extable test: tree not exported or empty (ret=%d)\n", ret);
		return ret ? ret : -ENODATA;
	}

	if (!bonsai_verify_crc(bt)) {
		pr_err("live extable test: bonsai_verify_crc failed (crc=0x%08x)\n", bt->seal_crc);
		errs++;
	}

	for (i = 0; i < count; i++) {
		const struct exception_table_entry *e = &start[i];
		unsigned long insn = ex_to_insn_test(e);
		const struct exception_table_entry *found_bt, *found_bs;

		found_bt = bonsai_find(bt, insn);
		found_bs = search_extable(start, count, insn);

		if (found_bt != e || found_bs != e) {
			if (errs < 5)
				pr_err("extable match error slot %zu insn=0x%lx: exp=%p bt=%p bs=%p\n",
				       i, insn, e, found_bt, found_bs);
			errs++;
		}
	}

	/* Negative probe: ensure non-existent instruction addresses return NULL */
	for (i = 0; i < min_t(size_t, count, 200); i++) {
		unsigned long bogus = ex_to_insn_test(&start[i]) ^ 0x1;
		const struct exception_table_entry *found_bt, *found_bs;

		found_bt = bonsai_find(bt, bogus);
		found_bs = search_extable(start, count, bogus);

		if (found_bt != found_bs) {
			if (errs < 5)
				pr_err("extable negative probe mismatch addr=0x%lx: bt=%p bs=%p\n",
				       bogus, found_bt, found_bs);
			errs++;
		}
	}

	if (errs) {
		pr_err("live extable test: FAIL (%zu errors over %zu entries)\n", errs, count);
		return -EINVAL;
	}

	pr_info("live extable test (%zu entries, height %u, %u nodes): PASS\n",
		count, bt->height, bt->node_count);
	return 0;
}

static void bench_live_extable(unsigned int num_lookups_req)
{
	struct bonsai_tree *bt_live = NULL, bt_bench;
	struct maple_tree mt_bench;
	const struct exception_table_entry *start = NULL;
	size_t count = 0, i;
	ktime_t t0, t1;
	u64 bt_build_ns, mt_build_ns;
	u64 bs_seq_ns, bt_seq_ns, mt_seq_ns;
	u64 bs_rnd_ns, bt_rnd_ns, mt_rnd_ns;
	u64 bt_teardown_ns, mt_teardown_ns;
	unsigned long *rnd_insns;
	void *sink = NULL;
	unsigned int lookups = num_lookups_req ? num_lookups_req : 1000000;
	int ret;

	ret = extable_export_bonsai_tree(&bt_live, &start, &count);
	if (ret || !bt_live || !bt_live->root_idx || !start || !count)
		return;

	rnd_insns = kmalloc_array(1024, sizeof(*rnd_insns), GFP_KERNEL);
	if (!rnd_insns)
		return;

	for (i = 0; i < 1024; i++) {
		unsigned int idx = get_random_u32_below(count);
		rnd_insns[i] = ex_to_insn_test(&start[idx]);
	}

	/* 0. Build Benchmark */
	bonsai_init(&bt_bench);
	t0 = ktime_get();
	bonsai_init_hint(&bt_bench, count, GFP_KERNEL);
	for (i = 0; i < count; i++)
		bonsai_store(&bt_bench, ex_to_insn_test(&start[i]), (void *)&start[i], GFP_KERNEL);
	bonsai_seal(&bt_bench);
	t1 = ktime_get();
	bt_build_ns = ktime_to_ns(ktime_sub(t1, t0));

	mt_init_flags(&mt_bench, 0);
	t0 = ktime_get();
	for (i = 0; i < count; i++)
		mtree_store_range(&mt_bench, ex_to_insn_test(&start[i]),
				  ex_to_insn_test(&start[i]), (void *)&start[i], GFP_KERNEL);
	t1 = ktime_get();
	mt_build_ns = ktime_to_ns(ktime_sub(t1, t0));

	/* 1. Sequential Lookup Benchmark */
	t0 = ktime_get();
	for (i = 0; i < lookups; i++) {
		unsigned long insn = ex_to_insn_test(&start[i % count]);
		sink = (void *)search_extable(start, count, insn);
		OPTIMIZER_HIDE_VAR(sink);
	}
	t1 = ktime_get();
	bs_seq_ns = ktime_to_ns(ktime_sub(t1, t0));

	t0 = ktime_get();
	for (i = 0; i < lookups; i++) {
		unsigned long insn = ex_to_insn_test(&start[i % count]);
		sink = bonsai_find(bt_live, insn);
		OPTIMIZER_HIDE_VAR(sink);
	}
	t1 = ktime_get();
	bt_seq_ns = ktime_to_ns(ktime_sub(t1, t0));

	t0 = ktime_get();
	for (i = 0; i < lookups; i++) {
		unsigned long insn = ex_to_insn_test(&start[i % count]);
		sink = mtree_load(&mt_bench, insn);
		OPTIMIZER_HIDE_VAR(sink);
	}
	t1 = ktime_get();
	mt_seq_ns = ktime_to_ns(ktime_sub(t1, t0));

	/* 2. Random Lookup Benchmark */
	t0 = ktime_get();
	for (i = 0; i < lookups; i++) {
		unsigned long insn = rnd_insns[i & 1023];
		sink = (void *)search_extable(start, count, insn);
		OPTIMIZER_HIDE_VAR(sink);
	}
	t1 = ktime_get();
	bs_rnd_ns = ktime_to_ns(ktime_sub(t1, t0));

	t0 = ktime_get();
	for (i = 0; i < lookups; i++) {
		unsigned long insn = rnd_insns[i & 1023];
		sink = bonsai_find(bt_live, insn);
		OPTIMIZER_HIDE_VAR(sink);
	}
	t1 = ktime_get();
	bt_rnd_ns = ktime_to_ns(ktime_sub(t1, t0));

	t0 = ktime_get();
	for (i = 0; i < lookups; i++) {
		unsigned long insn = rnd_insns[i & 1023];
		sink = mtree_load(&mt_bench, insn);
		OPTIMIZER_HIDE_VAR(sink);
	}
	t1 = ktime_get();
	mt_rnd_ns = ktime_to_ns(ktime_sub(t1, t0));

	/* 3. Teardown Benchmark */
	t0 = ktime_get();
	bonsai_destroy(&bt_bench);
	t1 = ktime_get();
	bt_teardown_ns = ktime_to_ns(ktime_sub(t1, t0));

	t0 = ktime_get();
	mtree_destroy(&mt_bench);
	t1 = ktime_get();
	mt_teardown_ns = ktime_to_ns(ktime_sub(t1, t0));

	kfree(rnd_insns);

	pr_info("=== Live Exception Table Benchmark (%zu entries, %u lookups) ===\n",
		count, lookups);
	pr_info("  Memory   : Flat=%zu B | Maple=~%zu B | Bonsai=%zu B (nodes=%u, h=%u)\n",
		count * sizeof(struct exception_table_entry),
		(count / 10 + 1) * 256,
		(size_t)bt_live->node_count * BONSAI_NODE_SIZE,
		bt_live->node_count, bt_live->height);
	pr_info("  Build    : Maple=%llu us | Bonsai=%llu us\n",
		mt_build_ns / 1000, bt_build_ns / 1000);
	pr_info("  Teardown : Maple=%llu ns | Bonsai=%llu ns\n",
		mt_teardown_ns, bt_teardown_ns);
	pr_info("  Seq Look : BSearch=%llu ns/op | Maple=%llu ns/op | Bonsai=%llu ns/op\n",
		bs_seq_ns / lookups, mt_seq_ns / lookups, bt_seq_ns / lookups);
	pr_info("  Rnd Look : BSearch=%llu ns/op | Maple=%llu ns/op | Bonsai=%llu ns/op\n",
		bs_rnd_ns / lookups, mt_rnd_ns / lookups, bt_rnd_ns / lookups);
}

static int test_bonsai_live_jump_label(void)
{
	struct bonsai_tree *bt = NULL;
	struct jump_entry *start = NULL;
	size_t count = 0, i, errs = 0;
	int ret;

	test_bonsai_dummy_branch();

	ret = jump_label_export_bonsai_tree(&bt, &start, &count);
	if (ret || !bt || !bt->root_idx || !start || !count) {
		pr_err("live jump_label test: tree not exported or empty (ret=%d)\n", ret);
		return ret ? ret : -ENODATA;
	}

	if (!bonsai_verify_crc(bt)) {
		pr_err("live jump_label test: bonsai_verify_crc failed (crc=0x%08x)\n", bt->seal_crc);
		errs++;
	}

	for (i = 0; i < count; i++) {
		struct jump_entry *e = &start[i];
		unsigned long code = jump_entry_code(e);
		struct jump_entry *found_bt;

		found_bt = bonsai_lookup(bt, code);
		if (found_bt != e) {
			if (errs < 5)
				pr_err("jump_label match error slot %zu code=0x%lx: exp=%p bt=%p\n",
				       i, code, e, found_bt);
			errs++;
		}
	}

	/* Mid-range lookup (skip init entries whose memory was freed after boot) */
	for (i = 0; i < count; i++) {
		struct jump_entry *e = &start[i];
		unsigned long code = jump_entry_code(e);
		struct jump_entry *found_bt;

		if (!jump_entry_is_init(e)) {
			int sz = jump_entry_size(e);

			if (sz > 1) {
				found_bt = bonsai_lookup(bt, code + 1);
				if (found_bt != e) {
					if (errs < 5)
						pr_err("jump_label mid-range match error slot %zu code=0x%lx+1: exp=%p bt=%p\n",
						       i, code, e, found_bt);
					errs++;
				}
			}
		}
	}

	/* Negative probe: compare bonsai-accelerated text_reserved against linear scan */
	for (i = 0; i < min_t(size_t, count, 200); i++) {
		unsigned long bogus;
		int res_bt, res_lin = 0;
		size_t j;

		if (jump_entry_is_init(&start[i]))
			continue;

		bogus = jump_entry_code(&start[i]) - 1;
		res_bt = jump_label_text_reserved((void *)bogus, (void *)bogus);

		for (j = 0; j < count; j++) {
			if (!jump_entry_is_init(&start[j])) {
				unsigned long s = jump_entry_code(&start[j]);
				int sz = jump_entry_size(&start[j]);

				if (bogus >= s && bogus < s + sz) {
					res_lin = 1;
					break;
				}
			}
		}

		if (res_bt != res_lin) {
			if (errs < 5)
				pr_err("jump_label negative probe mismatch addr=0x%lx: bt=%d lin=%d\n",
				       bogus, res_bt, res_lin);
			errs++;
		}
	}

#if defined(CONFIG_MODULES) && defined(MODULE)
	if (THIS_MODULE->num_jump_entries) {
		struct jump_entry *me = THIS_MODULE->jump_entries;
		size_t mcount = THIS_MODULE->num_jump_entries;
		struct bonsai_tree *mbt = &THIS_MODULE->jump_tree;

		if (!mbt->root_idx) {
			pr_err("live jump_label module test: THIS_MODULE tree empty\n");
			errs++;
		} else {
			if (!bonsai_verify_crc(mbt)) {
				pr_err("live module jump_label test: bonsai_verify_crc failed (crc=0x%08x)\n",
				       mbt->seal_crc);
				errs++;
			}

			for (i = 0; i < mcount; i++) {
				unsigned long code = jump_entry_code(&me[i]);
				struct jump_entry *found = bonsai_lookup(mbt, code);
				int res;

				if (found != &me[i]) {
					pr_err("module jump_label match error slot %zu code=0x%lx\n", i, code);
					errs++;
				}

				res = jump_label_text_reserved((void *)code, (void *)code);
				if (res != 1) {
					pr_err("module jump_label text_reserved failed (res=%d) at 0x%lx\n",
					       res, code);
					errs++;
				}
			}
			pr_info("live module jump_label test (%zu entries): PASS\n", mcount);
		}
	}
#endif

	if (errs) {
		pr_err("live jump_label test: FAIL (%zu errors over %zu entries)\n", errs, count);
		return -EINVAL;
	}

	pr_info("live jump_label test (%zu entries, height %u, %u nodes): PASS\n",
		count, bt->height, bt->node_count);
	return 0;
}

static void bench_live_jump_label(unsigned int num_lookups_req)
{
	struct bonsai_tree *bt_live = NULL, bt_bench;
	struct maple_tree mt_bench;
	struct jump_entry *start = NULL;
	size_t count = 0, i;
	ktime_t t0, t1;
	u64 bt_build_ns, mt_build_ns;
	u64 lin_seq_ns, bt_seq_ns, mt_seq_ns;
	u64 lin_rnd_ns, bt_rnd_ns, mt_rnd_ns;
	u64 bt_teardown_ns, mt_teardown_ns;
	unsigned long *rnd_codes;
	void *sink = NULL;
	unsigned int lookups = num_lookups_req ? num_lookups_req : 1000000;
	unsigned int lin_lookups = min_t(unsigned int, lookups, 2000);
	int ret;

	ret = jump_label_export_bonsai_tree(&bt_live, &start, &count);
	if (ret || !bt_live || !bt_live->root_idx || !start || !count)
		return;

	rnd_codes = kmalloc_array(1024, sizeof(*rnd_codes), GFP_KERNEL);
	if (!rnd_codes)
		return;

	for (i = 0; i < 1024; i++) {
		unsigned int idx = get_random_u32_below(count);
		rnd_codes[i] = jump_entry_code(&start[idx]);
	}

	/* 0. Build Benchmark */
	bonsai_init(&bt_bench);
	t0 = ktime_get();
	bonsai_init_hint(&bt_bench, count, GFP_KERNEL);
	for (i = 0; i < count; i++) {
		unsigned long s = jump_entry_code(&start[i]);
		int sz = jump_entry_is_init(&start[i]) ? 5 : jump_entry_size(&start[i]);
		unsigned long e = s + sz - 1;
		bonsai_store_range(&bt_bench, s, e, (void *)&start[i], GFP_KERNEL);
	}
	bonsai_seal(&bt_bench);
	t1 = ktime_get();
	bt_build_ns = ktime_to_ns(ktime_sub(t1, t0));

	mt_init_flags(&mt_bench, 0);
	t0 = ktime_get();
	for (i = 0; i < count; i++) {
		unsigned long s = jump_entry_code(&start[i]);
		int sz = jump_entry_is_init(&start[i]) ? 5 : jump_entry_size(&start[i]);
		unsigned long e = s + sz - 1;
		mtree_store_range(&mt_bench, s, e, (void *)&start[i], GFP_KERNEL);
	}
	t1 = ktime_get();
	mt_build_ns = ktime_to_ns(ktime_sub(t1, t0));

	/* 1. Sequential Lookup Benchmark */
	t0 = ktime_get();
	for (i = 0; i < lin_lookups; i++) {
		unsigned long code = jump_entry_code(&start[i % count]);
		size_t j;
		for (j = 0; j < count; j++) {
			unsigned long s = jump_entry_code(&start[j]);
			int sz = jump_entry_is_init(&start[j]) ? 5 : jump_entry_size(&start[j]);
			unsigned long e = s + sz;
			if (code >= s && code < e) {
				sink = &start[j];
				break;
			}
		}
		OPTIMIZER_HIDE_VAR(sink);
	}
	t1 = ktime_get();
	lin_seq_ns = ktime_to_ns(ktime_sub(t1, t0));

	t0 = ktime_get();
	for (i = 0; i < lookups; i++) {
		unsigned long code = jump_entry_code(&start[i % count]);
		sink = bonsai_lookup(bt_live, code);
		OPTIMIZER_HIDE_VAR(sink);
	}
	t1 = ktime_get();
	bt_seq_ns = ktime_to_ns(ktime_sub(t1, t0));

	t0 = ktime_get();
	for (i = 0; i < lookups; i++) {
		unsigned long code = jump_entry_code(&start[i % count]);
		sink = mtree_load(&mt_bench, code);
		OPTIMIZER_HIDE_VAR(sink);
	}
	t1 = ktime_get();
	mt_seq_ns = ktime_to_ns(ktime_sub(t1, t0));

	/* 2. Random Lookup Benchmark */
	t0 = ktime_get();
	for (i = 0; i < lin_lookups; i++) {
		unsigned long code = rnd_codes[i & 1023];
		size_t j;
		for (j = 0; j < count; j++) {
			unsigned long s = jump_entry_code(&start[j]);
			int sz = jump_entry_is_init(&start[j]) ? 5 : jump_entry_size(&start[j]);
			unsigned long e = s + sz;
			if (code >= s && code < e) {
				sink = &start[j];
				break;
			}
		}
		OPTIMIZER_HIDE_VAR(sink);
	}
	t1 = ktime_get();
	lin_rnd_ns = ktime_to_ns(ktime_sub(t1, t0));

	t0 = ktime_get();
	for (i = 0; i < lookups; i++) {
		unsigned long code = rnd_codes[i & 1023];
		sink = bonsai_lookup(bt_live, code);
		OPTIMIZER_HIDE_VAR(sink);
	}
	t1 = ktime_get();
	bt_rnd_ns = ktime_to_ns(ktime_sub(t1, t0));

	t0 = ktime_get();
	for (i = 0; i < lookups; i++) {
		unsigned long code = rnd_codes[i & 1023];
		sink = mtree_load(&mt_bench, code);
		OPTIMIZER_HIDE_VAR(sink);
	}
	t1 = ktime_get();
	mt_rnd_ns = ktime_to_ns(ktime_sub(t1, t0));

	/* 3. Teardown Benchmark */
	t0 = ktime_get();
	bonsai_destroy(&bt_bench);
	t1 = ktime_get();
	bt_teardown_ns = ktime_to_ns(ktime_sub(t1, t0));

	t0 = ktime_get();
	mtree_destroy(&mt_bench);
	t1 = ktime_get();
	mt_teardown_ns = ktime_to_ns(ktime_sub(t1, t0));

	kfree(rnd_codes);

	pr_info("=== Live Jump Label Benchmark (%zu entries, %u lookups) ===\n",
		count, lookups);
	pr_info("  Memory   : Flat=%zu B | Maple=~%zu B | Bonsai=%zu B (nodes=%u, h=%u)\n",
		count * sizeof(struct jump_entry),
		(count / 10 + 1) * 256,
		(size_t)bt_live->node_count * BONSAI_NODE_SIZE,
		bt_live->node_count, bt_live->height);
	pr_info("  Build    : Maple=%llu us | Bonsai=%llu us\n",
		mt_build_ns / 1000, bt_build_ns / 1000);
	pr_info("  Teardown : Maple=%llu ns | Bonsai=%llu ns\n",
		mt_teardown_ns, bt_teardown_ns);
	pr_info("  Seq Look : Linear=%llu ns/op | Maple=%llu ns/op | Bonsai=%llu ns/op\n",
		lin_seq_ns / lin_lookups, mt_seq_ns / lookups, bt_seq_ns / lookups);
	pr_info("  Rnd Look : Linear=%llu ns/op | Maple=%llu ns/op | Bonsai=%llu ns/op\n",
		lin_rnd_ns / lin_lookups, mt_rnd_ns / lookups, bt_rnd_ns / lookups);
}

static int test_bonsai_live_mod_tree(void)
{
#if defined(CONFIG_MODULES) && defined(MODULE)
	struct module *mod;
	int errs = 0;

	/* 0. Query address inside test_bonsai_tree */
	mod = __module_address((unsigned long)&test_bonsai_live_mod_tree);
	if (mod != THIS_MODULE) {
		pr_err("live mod_tree test: &test_bonsai_live_mod_tree resolved to %p, expected %p (%s)\n",
		       mod, THIS_MODULE, THIS_MODULE->name);
		errs++;
	}

	/* 1. Query text address */
	mod = __module_text_address((unsigned long)&test_bonsai_live_mod_tree);
	if (mod != THIS_MODULE) {
		pr_err("live mod_tree test: text_addr resolved to %p, expected %p\n",
		       mod, THIS_MODULE);
		errs++;
	}

	/* 2. Verify all memory segments */
	for_each_mod_mem_type(type) {
		struct module_memory *mem = &THIS_MODULE->mem[type];

		if (mem->size) {
			unsigned long s = (unsigned long)mem->base;
			unsigned long e = s + mem->size - 1;
			unsigned long mid = s + mem->size / 2;

			if (__module_address(s) != THIS_MODULE) {
				pr_err("live mod_tree test: start 0x%lx not matched for mem type %d\n",
				       s, type);
				errs++;
			}
			if (__module_address(e) != THIS_MODULE) {
				pr_err("live mod_tree test: end 0x%lx not matched for mem type %d\n",
				       e, type);
				errs++;
			}
			if (__module_address(mid) != THIS_MODULE) {
				pr_err("live mod_tree test: mid 0x%lx not matched for mem type %d\n",
				       mid, type);
				errs++;
			}
		}
	}

	/* 3. Negative probe: address immediately before module text base */
	if (THIS_MODULE->mem[MOD_TEXT].size) {
		unsigned long s = (unsigned long)THIS_MODULE->mem[MOD_TEXT].base;
		struct module *neg = __module_address(s - 1);

		if (neg == THIS_MODULE) {
			pr_err("live mod_tree test: negative probe 0x%lx false positive\n", s - 1);
			errs++;
		}
	}

	if (errs) {
		pr_err("live mod_tree test: FAIL (%d errors)\n", errs);
		return -EINVAL;
	}

	pr_info("live mod_tree test: PASS\n");
#endif
	return 0;
}

static void bench_live_mod_tree(unsigned int num_lookups_req)
{
#if defined(CONFIG_MODULES) && defined(MODULE)
	unsigned int lookups = num_lookups_req ? num_lookups_req : 500000;
	ktime_t t0, t1;
	u64 bt_ns;
	unsigned int i;
	unsigned long addr = (unsigned long)&test_bonsai_live_mod_tree;
	void *sink = NULL;

	t0 = ktime_get();
	for (i = 0; i < lookups; i++) {
		sink = __module_address(addr);
		OPTIMIZER_HIDE_VAR(sink);
	}
	t1 = ktime_get();
	bt_ns = ktime_to_ns(ktime_sub(t1, t0));

	pr_info("=== Live Module Tree Lookup Benchmark (%u lookups) ===\n", lookups);
	pr_info("  Lookup latency : Bonsai = %llu ns/op (mod=%s)\n",
		bt_ns / lookups, THIS_MODULE->name);
#endif
}

static int test_bonsai_live_tracepoint(void)
{
	struct bonsai_tree *bt = NULL;
	tracepoint_ptr_t *start = NULL;
	size_t count = 0, i, errs = 0;
	int ret;

	ret = tracepoint_export_bonsai_tree(&bt, &start, &count);
	if (ret || !bt || !bt->root_idx || !start || !count) {
		pr_err("live tracepoint test: tree not exported or empty (ret=%d)\n", ret);
		return ret ? ret : -ENODATA;
	}

	if (!bonsai_verify_crc(bt)) {
		pr_err("live tracepoint test: bonsai_verify_crc failed (crc=0x%08x)\n", bt->seal_crc);
		errs++;
	}

	/* 0. Forward validation: each registered tracepoint resolves by name */
	for (i = 0; i < count; i++) {
		struct tracepoint *tp = tracepoint_ptr_deref(&start[i]);
		struct tracepoint *found;

		found = tracepoint_find(tp->name);
		if (found != tp) {
			if (errs < 5)
				pr_err("tracepoint match error slot %zu name=%s: exp=%p found=%p\n",
				       i, tp->name, tp, found);
			errs++;
		}
	}

	/* 1. Negative probe */
	if (tracepoint_find("non_existent_tracepoint_99999") != NULL) {
		pr_err("tracepoint negative probe false positive\n");
		errs++;
	}

	if (errs) {
		pr_err("live tracepoint test: FAIL (%zu errors over %zu entries)\n", errs, count);
		return -EINVAL;
	}

	pr_info("live tracepoint test (%zu entries, height %u, %u nodes): PASS\n",
		count, bt->height, bt->node_count);
	return 0;
}

static void bench_live_tracepoint(unsigned int num_lookups_req)
{
	struct bonsai_tree *bt_live = NULL;
	tracepoint_ptr_t *start = NULL;
	size_t count = 0, i;
	ktime_t t0, t1;
	u64 lin_seq_ns, bt_seq_ns;
	u64 lin_rnd_ns, bt_rnd_ns;
	const char **rnd_names;
	void *sink = NULL;
	unsigned int lookups = num_lookups_req ? num_lookups_req : 500000;
	unsigned int lin_lookups = min_t(unsigned int, lookups, 2000);
	int ret;

	ret = tracepoint_export_bonsai_tree(&bt_live, &start, &count);
	if (ret || !bt_live || !bt_live->root_idx || !start || !count)
		return;

	rnd_names = kmalloc_array(1024, sizeof(*rnd_names), GFP_KERNEL);
	if (!rnd_names)
		return;

	for (i = 0; i < 1024; i++) {
		unsigned int idx = get_random_u32_below(count);
		rnd_names[i] = tracepoint_ptr_deref(&start[idx])->name;
	}

	/* 0. Sequential Lookup Benchmark: Linear Scan vs Bonsai */
	t0 = ktime_get();
	for (i = 0; i < lin_lookups; i++) {
		const char *target = tracepoint_ptr_deref(&start[i % count])->name;
		size_t j;
		for (j = 0; j < count; j++) {
			struct tracepoint *tp = tracepoint_ptr_deref(&start[j]);
			if (strcmp(tp->name, target) == 0) {
				sink = tp;
				break;
			}
		}
		OPTIMIZER_HIDE_VAR(sink);
	}
	t1 = ktime_get();
	lin_seq_ns = ktime_to_ns(ktime_sub(t1, t0));

	t0 = ktime_get();
	for (i = 0; i < lookups; i++) {
		const char *target = tracepoint_ptr_deref(&start[i % count])->name;
		sink = tracepoint_find(target);
		OPTIMIZER_HIDE_VAR(sink);
	}
	t1 = ktime_get();
	bt_seq_ns = ktime_to_ns(ktime_sub(t1, t0));

	/* 1. Random Lookup Benchmark: Linear Scan vs Bonsai */
	t0 = ktime_get();
	for (i = 0; i < lin_lookups; i++) {
		const char *target = rnd_names[i & 1023];
		size_t j;
		for (j = 0; j < count; j++) {
			struct tracepoint *tp = tracepoint_ptr_deref(&start[j]);
			if (strcmp(tp->name, target) == 0) {
				sink = tp;
				break;
			}
		}
		OPTIMIZER_HIDE_VAR(sink);
	}
	t1 = ktime_get();
	lin_rnd_ns = ktime_to_ns(ktime_sub(t1, t0));

	t0 = ktime_get();
	for (i = 0; i < lookups; i++) {
		const char *target = rnd_names[i & 1023];
		sink = tracepoint_find(target);
		OPTIMIZER_HIDE_VAR(sink);
	}
	t1 = ktime_get();
	bt_rnd_ns = ktime_to_ns(ktime_sub(t1, t0));

	kfree(rnd_names);

	pr_info("=== Live Tracepoint Lookup Benchmark (%zu entries, %u lookups) ===\n",
		count, lookups);
	pr_info("  Memory   : Flat=%zu B | Bonsai=%zu B (nodes=%u, h=%u)\n",
		count * sizeof(tracepoint_ptr_t),
		(size_t)bt_live->node_count * BONSAI_NODE_SIZE,
		bt_live->node_count, bt_live->height);
	pr_info("  Seq Look : Linear=%llu ns/op | Bonsai=%llu ns/op\n",
		lin_seq_ns / lin_lookups, bt_seq_ns / lookups);
	pr_info("  Rnd Look : Linear=%llu ns/op | Bonsai=%llu ns/op\n",
		lin_rnd_ns / lin_lookups, bt_rnd_ns / lookups);
}

static int test_bonsai_live_kallsyms(void)
{
	static const char * const test_symbols[] = {
		"schedule",
		"vfs_read",
		"do_exit",
		"_printk",
		"vfree",
		"kfree",
		"panic",
	};
	char symname[KSYM_NAME_LEN];
	size_t i;
	int errs = 0;

	for (i = 0; i < ARRAY_SIZE(test_symbols); i++) {
		const char *name = test_symbols[i];
		unsigned long addr = kallsyms_lookup_name(name);

		if (!addr) {
			pr_err("kallsyms test: symbol %s not found via kallsyms_lookup_name\n", name);
			errs++;
			continue;
		}

		if (lookup_symbol_name(addr, symname) != 0) {
			pr_err("kallsyms test: addr 0x%lx for %s failed lookup_symbol_name\n", addr, name);
			errs++;
			continue;
		}

		if (strcmp(symname, name) != 0) {
			pr_err("kallsyms test: addr 0x%lx resolved to '%s', expected '%s'\n",
			       addr, symname, name);
			errs++;
		}
	}

	/* Negative probe */
	if (kallsyms_lookup_name("non_existent_symbol_xyz99999") != 0) {
		pr_err("kallsyms test: negative probe false positive\n");
		errs++;
	}

	if (errs) {
		pr_err("live kallsyms test: FAIL (%d errors)\n", errs);
		return -EINVAL;
	}

	pr_info("live kallsyms test (%zu symbols): PASS\n", ARRAY_SIZE(test_symbols));
	return 0;
}

static void bench_live_kallsyms(unsigned int num_lookups_req)
{
	static const char * const test_symbols[] = {
		"schedule",
		"vfs_read",
		"do_exit",
		"_printk",
		"vfree",
		"kfree",
		"panic",
	};
	unsigned long addrs[ARRAY_SIZE(test_symbols)];
	char symname[KSYM_NAME_LEN];
	unsigned int lookups = num_lookups_req ? min_t(unsigned int, num_lookups_req, 100000) : 100000;
	ktime_t t0, t1;
	u64 name_lookup_ns, addr_lookup_ns;
	size_t i;
	unsigned long addr_sink = 0;
	int ret_sink = 0;

	for (i = 0; i < ARRAY_SIZE(test_symbols); i++)
		addrs[i] = kallsyms_lookup_name(test_symbols[i]);

	/* Name lookup benchmark */
	t0 = ktime_get();
	for (i = 0; i < lookups; i++) {
		const char *name = test_symbols[i % ARRAY_SIZE(test_symbols)];
		addr_sink = kallsyms_lookup_name(name);
		OPTIMIZER_HIDE_VAR(addr_sink);
	}
	t1 = ktime_get();
	name_lookup_ns = ktime_to_ns(ktime_sub(t1, t0));

	/* Address lookup benchmark */
	t0 = ktime_get();
	for (i = 0; i < lookups; i++) {
		unsigned long a = addrs[i % ARRAY_SIZE(test_symbols)];
		ret_sink = lookup_symbol_name(a, symname);
		OPTIMIZER_HIDE_VAR(ret_sink);
	}
	t1 = ktime_get();
	addr_lookup_ns = ktime_to_ns(ktime_sub(t1, t0));

	pr_info("=== Live Kallsyms Direct-Offset Benchmark (%u lookups) ===\n", lookups);
	pr_info("  Name Lookup : %llu ns/op (kallsyms_lookup_name)\n", name_lookup_ns / lookups);
	pr_info("  Addr Lookup : %llu ns/op (lookup_symbol_name)\n", addr_lookup_ns / lookups);
}

static const unsigned int scale_steps[] = {
	10, 50, 250, 1000, 4000, 8192, 16384
};

struct ddebug_bench_entry {
	u64 total_ns;
	u64 avg_ns;
	u64 teardown_ns;
	u64 teardown_avg_ns;
	unsigned int iters;
	unsigned int items;
	size_t bytes_allocated;
	unsigned int node_count;
};

static struct ddebug_bench_entry bench_stats_bt;
static struct ddebug_bench_entry bench_stats_mt;
static struct ddebug_bench_entry bench_stats_repot;
static struct dentry *test_bonsai_debugfs_dir;

static noinline void test_bench_run_clone_bt(unsigned int iters, struct ddebug_bench_entry *stats)
{
	struct bonsai_tree bt_live, bt_clone;
	struct _ddebug *descs = NULL;
	size_t num_descs = 0;
	ktime_t t0, t1;
	u64 clone_total_ns = 0, teardown_total_ns = 0;
	unsigned int i;
	int ret;

	memset(stats, 0, sizeof(*stats));
	bonsai_init(&bt_live);
	ret = ddebug_export_builtin_site_map(&bt_live, NULL, &descs, &num_descs);
	if (ret || !bt_live.root_idx)
		return;

	stats->iters = iters;
	stats->items = bt_live.entry_count;
	stats->node_count = bt_live.node_count;
	stats->bytes_allocated = bt_live.node_count * BONSAI_NODE_SIZE;

	for (i = 0; i < iters; i++) {
		bonsai_init(&bt_clone);
		t0 = ktime_get();
		bonsai_clone(&bt_live, &bt_clone, GFP_KERNEL);
		t1 = ktime_get();
		clone_total_ns += ktime_to_ns(ktime_sub(t1, t0));

		t0 = ktime_get();
		bonsai_destroy(&bt_clone);
		t1 = ktime_get();
		teardown_total_ns += ktime_to_ns(ktime_sub(t1, t0));
	}

	stats->total_ns = clone_total_ns;
	stats->avg_ns = clone_total_ns / (iters ? iters : 1);
	stats->teardown_ns = teardown_total_ns;
	stats->teardown_avg_ns = teardown_total_ns / (iters ? iters : 1);
	bonsai_destroy(&bt_live);
}

static noinline void test_bench_run_clone_mt(unsigned int iters, struct ddebug_bench_entry *stats)
{
	struct bonsai_tree bt_live;
	struct maple_tree mt;
	struct _ddebug *descs = NULL;
	size_t num_descs = 0;
	ktime_t t0, t1;
	u64 build_total_ns = 0, teardown_total_ns = 0;
	unsigned int i;
	int ret;

	memset(stats, 0, sizeof(*stats));
	bonsai_init(&bt_live);
	ret = ddebug_export_builtin_site_map(&bt_live, NULL, &descs, &num_descs);
	if (ret || !bt_live.root_idx)
		return;

	stats->iters = iters;
	stats->items = bt_live.entry_count;
	stats->bytes_allocated = (bt_live.entry_count / 10 + 1) * 256;

	for (i = 0; i < iters; i++) {
		mt_init_flags(&mt, 0);
		t0 = ktime_get();
		bonsai_to_maple(&bt_live, &mt, GFP_KERNEL);
		t1 = ktime_get();
		build_total_ns += ktime_to_ns(ktime_sub(t1, t0));

		t0 = ktime_get();
		mtree_destroy(&mt);
		t1 = ktime_get();
		teardown_total_ns += ktime_to_ns(ktime_sub(t1, t0));
	}

	stats->total_ns = build_total_ns;
	stats->avg_ns = build_total_ns / (iters ? iters : 1);
	stats->teardown_ns = teardown_total_ns;
	stats->teardown_avg_ns = teardown_total_ns / (iters ? iters : 1);
	bonsai_destroy(&bt_live);
}

static noinline void test_bench_run_repot_mt_bt(unsigned int iters, struct ddebug_bench_entry *stats)
{
	struct maple_tree mt_live;
	struct bonsai_tree bt_repot;
	struct _ddebug *descs = NULL;
	size_t num_descs = 0;
	ktime_t t0, t1;
	u64 repot_total_ns = 0, teardown_total_ns = 0;
	unsigned int i;
	int ret;

	memset(stats, 0, sizeof(*stats));
	mt_init_flags(&mt_live, 0);
	ret = ddebug_export_builtin_site_map(NULL, &mt_live, &descs, &num_descs);
	if (ret) {
		mtree_destroy(&mt_live);
		return;
	}

	stats->iters = iters;
	stats->items = num_descs * 3;

	for (i = 0; i < iters; i++) {
		bonsai_init(&bt_repot);
		t0 = ktime_get();
		maple_to_bonsai(&mt_live, &bt_repot, GFP_KERNEL);
		t1 = ktime_get();
		repot_total_ns += ktime_to_ns(ktime_sub(t1, t0));

		if (i == iters - 1) {
			stats->node_count = bt_repot.node_count;
			stats->bytes_allocated = bt_repot.node_count * BONSAI_NODE_SIZE;
		}

		t0 = ktime_get();
		bonsai_destroy(&bt_repot);
		t1 = ktime_get();
		teardown_total_ns += ktime_to_ns(ktime_sub(t1, t0));
	}

	stats->total_ns = repot_total_ns;
	stats->avg_ns = repot_total_ns / (iters ? iters : 1);
	stats->teardown_ns = teardown_total_ns;
	stats->teardown_avg_ns = teardown_total_ns / (iters ? iters : 1);
	mtree_destroy(&mt_live);
}

static int test_bench_show(struct seq_file *m, void *p)
{
	struct ddebug_bench_entry *st = m->private;

	if (!st || !st->iters) {
		seq_puts(m, "# No benchmark run recorded. Echo <iterations> to run.\n");
		return 0;
	}

	seq_printf(m, "iterations: %u\nitems: %u\nbuild_us: %llu\nbuild_ns_per_op: %llu\nteardown_us: %llu\nteardown_ns_per_op: %llu\nnode_count: %u\nbytes: %zu\n",
		   st->iters, st->items, st->total_ns / 1000, st->avg_ns,
		   st->teardown_ns / 1000, st->teardown_avg_ns,
		   st->node_count, st->bytes_allocated);
	return 0;
}

static int test_bench_open(struct inode *inode, struct file *file)
{
	return single_open(file, test_bench_show, inode->i_private);
}

static ssize_t test_bench_clone_bt_write(struct file *file, const char __user *ubuf,
					 size_t len, loff_t *offp)
{
	unsigned int iters = 100;

	if (kstrtouint_from_user(ubuf, len, 0, &iters))
		return -EINVAL;

	test_bench_run_clone_bt(iters, &bench_stats_bt);
	pr_info("bench_clone_bt: %u iters, %u items, clone %llu us (%llu ns/op), teardown %llu us (%llu ns/op)\n",
		bench_stats_bt.iters, bench_stats_bt.items,
		bench_stats_bt.total_ns / 1000, bench_stats_bt.avg_ns,
		bench_stats_bt.teardown_ns / 1000, bench_stats_bt.teardown_avg_ns);

	return len;
}

static ssize_t test_bench_clone_mt_write(struct file *file, const char __user *ubuf,
					 size_t len, loff_t *offp)
{
	unsigned int iters = 100;

	if (kstrtouint_from_user(ubuf, len, 0, &iters))
		return -EINVAL;

	test_bench_run_clone_mt(iters, &bench_stats_mt);
	pr_info("bench_clone_mt: %u iters, %u items, graduate %llu us (%llu ns/op), teardown %llu us (%llu ns/op)\n",
		bench_stats_mt.iters, bench_stats_mt.items,
		bench_stats_mt.total_ns / 1000, bench_stats_mt.avg_ns,
		bench_stats_mt.teardown_ns / 1000, bench_stats_mt.teardown_avg_ns);

	return len;
}

static ssize_t test_bench_repot_write(struct file *file, const char __user *ubuf,
				      size_t len, loff_t *offp)
{
	unsigned int iters = 100;

	if (kstrtouint_from_user(ubuf, len, 0, &iters))
		return -EINVAL;

	test_bench_run_repot_mt_bt(iters, &bench_stats_repot);
	pr_info("bench_repot_mt_bt: %u iters, %u items, repot %llu us (%llu ns/op), teardown %llu us (%llu ns/op)\n",
		bench_stats_repot.iters, bench_stats_repot.items,
		bench_stats_repot.total_ns / 1000, bench_stats_repot.avg_ns,
		bench_stats_repot.teardown_ns / 1000, bench_stats_repot.teardown_avg_ns);

	return len;
}

static ssize_t test_bench_all_write(struct file *file, const char __user *ubuf,
				    size_t len, loff_t *offp)
{
	unsigned int iters = 100;

	if (kstrtouint_from_user(ubuf, len, 0, &iters))
		return -EINVAL;

	test_bench_run_clone_bt(iters, &bench_stats_bt);
	test_bench_run_clone_mt(iters, &bench_stats_mt);
	test_bench_run_repot_mt_bt(iters, &bench_stats_repot);

	pr_info("=== DynDbg Clone / Ingestion Benchmark (%u iters, %u items) ===\n",
		iters, bench_stats_bt.items);
	pr_info("  Clone Bonsai    : clone %llu us (%llu ns/op) | teardown %llu us (%llu ns/op) | %zu bytes (%u nodes)\n",
		bench_stats_bt.total_ns / 1000, bench_stats_bt.avg_ns,
		bench_stats_bt.teardown_ns / 1000, bench_stats_bt.teardown_avg_ns,
		bench_stats_bt.bytes_allocated, bench_stats_bt.node_count);
	pr_info("  Graduate Maple  : build %llu us (%llu ns/op) | teardown %llu us (%llu ns/op) | ~%zu bytes\n",
		bench_stats_mt.total_ns / 1000, bench_stats_mt.avg_ns,
		bench_stats_mt.teardown_ns / 1000, bench_stats_mt.teardown_avg_ns,
		bench_stats_mt.bytes_allocated);
	pr_info("  Repot to Bonsai : repot %llu us (%llu ns/op) | teardown %llu us (%llu ns/op) | %zu bytes (%u nodes)\n",
		bench_stats_repot.total_ns / 1000, bench_stats_repot.avg_ns,
		bench_stats_repot.teardown_ns / 1000, bench_stats_repot.teardown_avg_ns,
		bench_stats_repot.bytes_allocated, bench_stats_repot.node_count);

	return len;
}

static const struct file_operations test_bench_clone_bt_fops = {
	.owner = THIS_MODULE,
	.open = test_bench_open,
	.read = seq_read,
	.llseek = seq_lseek,
	.release = single_release,
	.write = test_bench_clone_bt_write,
};

static const struct file_operations test_bench_clone_mt_fops = {
	.owner = THIS_MODULE,
	.open = test_bench_open,
	.read = seq_read,
	.llseek = seq_lseek,
	.release = single_release,
	.write = test_bench_clone_mt_write,
};

static const struct file_operations test_bench_repot_fops = {
	.owner = THIS_MODULE,
	.open = test_bench_open,
	.read = seq_read,
	.llseek = seq_lseek,
	.release = single_release,
	.write = test_bench_repot_write,
};

static const struct file_operations test_bench_all_fops = {
	.owner = THIS_MODULE,
	.open = test_bench_open,
	.read = seq_read,
	.llseek = seq_lseek,
	.release = single_release,
	.write = test_bench_all_write,
};

static int run_live_tests(void)
{
	int failures = 0;

	if (test_bonsai_live_dyndbg())
		failures++;
	if (test_bonsai_live_extable())
		failures++;
	if (test_bonsai_live_jump_label())
		failures++;
	if (test_bonsai_live_mod_tree())
		failures++;
	if (test_bonsai_live_tracepoint())
		failures++;
	if (test_bonsai_live_kallsyms())
		failures++;
	return failures;
}

static int run_stress_tests(void)
{
	unsigned int i;
	int err, failures = 0;

	pr_info("--- Running Bonsai vs Maple Stress & Equivalence Validation (max_scale=%u) ---\n",
		max_scale);
	for (i = 0; i < ARRAY_SIZE(scale_steps); i++) {
		if (scale_steps[i] > max_scale)
			break;
		err = test_bonsai_maple_stress_equivalence(scale_steps[i]);
		if (err)
			failures++;
	}
	return failures;
}

static void run_benchmarks(void)
{
	unsigned int i;

	pr_info("--- Running Micro-Benchmark & Latency Telemetry (max_scale=%u, num_lookups=%u) ---\n",
		max_scale, num_lookups);
	bench_live_extable(num_lookups);
	bench_live_jump_label(num_lookups);
	bench_live_mod_tree(num_lookups);
	bench_live_tracepoint(num_lookups);
	bench_live_kallsyms(num_lookups);
	for (i = 0; i < ARRAY_SIZE(scale_steps); i++) {
		if (scale_steps[i] > max_scale)
			break;
		benchmark_scale(scale_steps[i]);
	}
	pr_info("Benchmark complete.\n");
}

static int param_set_bench(const char *val, const struct kernel_param *kp)
{
	bool nval;
	int ret = kstrtobool(val, &nval);

	if (ret)
		return ret;
	do_bench = nval;
	if (nval)
		run_benchmarks();
	return 0;
}

static const struct kernel_param_ops param_ops_bench = {
	.set = param_set_bench,
	.get = param_get_bool,
};
module_param_cb(do_bench, &param_ops_bench, &do_bench, 0644);
MODULE_PARM_DESC(do_bench, "Run micro-benchmark and latency telemetry on demand (write 1 to trigger)");

static int param_set_stress(const char *val, const struct kernel_param *kp)
{
	bool nval;
	int ret = kstrtobool(val, &nval);

	if (ret)
		return ret;
	do_stress = nval;
	if (nval)
		run_stress_tests();
	return 0;
}

static const struct kernel_param_ops param_ops_stress = {
	.set = param_set_stress,
	.get = param_get_bool,
};
module_param_cb(do_stress, &param_ops_stress, &do_stress, 0644);
MODULE_PARM_DESC(do_stress, "Run stress and equivalence validation tests on demand (write 1 to trigger)");

static int param_set_live(const char *val, const struct kernel_param *kp)
{
	bool nval;
	int ret = kstrtobool(val, &nval);

	if (ret)
		return ret;
	do_live = nval;
	if (nval)
		run_live_tests();
	return 0;
}

static const struct kernel_param_ops param_ops_live = {
	.set = param_set_live,
	.get = param_get_bool,
};
module_param_cb(do_live, &param_ops_live, &do_live, 0644);
MODULE_PARM_DESC(do_live, "Run live built-in and extable verification tests on demand (write 1 to trigger)");

module_param(max_scale, uint, 0644);
MODULE_PARM_DESC(max_scale, "Maximum scale (intervals) for stress/benchmark");

module_param(num_lookups, uint, 0644);
MODULE_PARM_DESC(num_lookups, "Number of lookups per scale in benchmark");

static int __init test_bonsai_init(void)
{
	int failures = 0;

	pr_info("Starting Bonsai Tree test harness (do_stress=%d, do_live=%d, do_bench=%d, max_scale=%u, num_lookups=%u)\n",
		do_stress, do_live, do_bench, max_scale, num_lookups);

	if (test_bonsai_invalidation())
		failures++;

	if (test_bonsai_tagged_multilevel())
		failures++;

	if (test_bonsai_clone())
		failures++;

	if (test_bonsai_maple_bridge())
		failures++;

	if (do_live)
		failures += run_live_tests();

	if (do_stress)
		failures += run_stress_tests();

	if (do_bench)
		run_benchmarks();

	if (failures) {
		pr_err("Test harness finished with %d failures\n", failures);
		return -EINVAL;
	}

	if (debugfs_initialized()) {
		struct dentry *parent = debugfs_lookup("dynamic_debug", NULL);

		test_bonsai_debugfs_dir = debugfs_create_dir("bench", parent);
		if (test_bonsai_debugfs_dir) {
			debugfs_create_file("clone_bt", 0644, test_bonsai_debugfs_dir,
					    &bench_stats_bt, &test_bench_clone_bt_fops);
			debugfs_create_file("clone_mt", 0644, test_bonsai_debugfs_dir,
					    &bench_stats_mt, &test_bench_clone_mt_fops);
			debugfs_create_file("repot_mt_bt", 0644, test_bonsai_debugfs_dir,
					    &bench_stats_repot, &test_bench_repot_fops);
			debugfs_create_file("bench_all", 0644, test_bonsai_debugfs_dir,
					    &bench_stats_bt, &test_bench_all_fops);
		}
	}

	pr_info("All tests passed successfully.\n");
	return 0;
}

static void __exit test_bonsai_exit(void)
{
	debugfs_remove_recursive(test_bonsai_debugfs_dir);
}

module_init(test_bonsai_init);
module_exit(test_bonsai_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Jim Cromie <jim.cromie@gmail.com>");
MODULE_DESCRIPTION("Bonsai Tree Performance Benchmark");
