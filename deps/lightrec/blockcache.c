// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * Copyright (C) 2015-2021 Paul Cercueil <paul@crapouillou.net>
 */

#include "blockcache.h"
#include "debug.h"
#include "lightrec-private.h"
#include "memmanager.h"
#include "reaper.h"
#include "recompiler.h"

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#if LIGHTREC_THREADED_BUILT
#include <pthread.h>
#endif

/* Must be power of two */
#define LUT_SIZE 0x4000

struct blockcache {
	struct lightrec_state *state;
#if LIGHTREC_THREADED_BUILT
	pthread_mutex_t lock;
#endif
	struct block * lut[LUT_SIZE];
};

static inline void cache_lock(struct blockcache *cache)
{
#if LIGHTREC_THREADED_BUILT
	if (ENABLE_THREADED_COMPILER)
		pthread_mutex_lock(&cache->lock);
#endif
}

static inline void cache_unlock(struct blockcache *cache)
{
#if LIGHTREC_THREADED_BUILT
	if (ENABLE_THREADED_COMPILER)
		pthread_mutex_unlock(&cache->lock);
#endif
}

u16 lightrec_get_lut_entry(const struct block *block)
{
	return (kunseg(block->pc) >> 2) & (LUT_SIZE - 1);
}

struct block * lightrec_find_block(struct blockcache *cache, u32 pc)
{
	struct block *block;

	pc = kunseg(pc);

	cache_lock(cache);
	for (block = cache->lut[(pc >> 2) & (LUT_SIZE - 1)];
	     block; block = block->next)
		if (kunseg(block->pc) == pc)
			break;
	cache_unlock(cache);

	return block;
}

struct block * lightrec_find_block_from_lut(struct blockcache *cache,
					    u16 lut_entry, u32 addr_in_block)
{
	struct block *block;
	u32 pc;

	addr_in_block = kunseg(addr_in_block);

	cache_lock(cache);
	for (block = cache->lut[lut_entry]; block; block = block->next) {
		pc = kunseg(block->pc);
		if (addr_in_block >= pc &&
		    addr_in_block < pc + (block->nb_ops << 2))
			break;
	}
	cache_unlock(cache);

	return block;
}

void remove_from_code_lut(struct blockcache *cache, struct block *block)
{
	struct lightrec_state *state = cache->state;
	u32 offset = lut_offset(block->pc);

	if (block->function) {
		memset(lut_address(state, offset), 0,
		       block->nb_ops * lut_elm_size(state));
	}
}

void lightrec_register_block(struct blockcache *cache, struct block *block)
{
	u32 pc = kunseg(block->pc);

	cache_lock(cache);
	block->next = cache->lut[(pc >> 2) & (LUT_SIZE - 1)];
	cache->lut[(pc >> 2) & (LUT_SIZE - 1)] = block;
	cache_unlock(cache);

	remove_from_code_lut(cache, block);
}

void lightrec_unregister_block(struct blockcache *cache, struct block *block)
{
	u32 pc = kunseg(block->pc);
	struct block *old;

	cache_lock(cache);
	old = cache->lut[(pc >> 2) & (LUT_SIZE - 1)];

	if (old == block) {
		cache->lut[(pc >> 2) & (LUT_SIZE - 1)] = old->next;
		cache_unlock(cache);
		return;
	}

	for (; old; old = old->next) {
		if (old->next == block) {
			old->next = block->next;
			cache_unlock(cache);
			return;
		}
	}
	cache_unlock(cache);

	pr_err("Block at "PC_FMT" is not in cache\n", block->pc);
}

static bool lightrec_block_is_old(const struct lightrec_state *state,
				  const struct block *block)
{
	u32 diff = state->current_cycle - block->precompile_date;

	return diff > (1 << 27); /* About 4 seconds */
}

static void lightrec_free_blocks(struct blockcache *cache,
				 const struct block *except, bool all)
{
	struct lightrec_state *state = cache->state;
	struct block *block, *prev;
	bool outdated;
	unsigned int i;
	u8 old_flags;

	for (i = 0; i < LUT_SIZE; i++) {
		cache_lock(cache);
		prev = NULL;
		for (block = cache->lut[i]; block; ) {
			if (except && block == except) {
				prev = block;
				block = block->next;
				continue;
			}

			outdated = all ||
				lightrec_block_is_old(state, block) ||
				lightrec_block_is_outdated(state, block);

			if (!outdated) {
				prev = block;
				block = block->next;
				continue;
			}

			old_flags = block_set_flags(block, BLOCK_IS_DEAD);
			if (old_flags & BLOCK_IS_DEAD) {
				prev = block;
				block = block->next;
				continue;
			}

			if (prev)
				prev->next = block->next;
			else
				cache->lut[i] = block->next;
			block->next = NULL;

			cache_unlock(cache);

			if (ENABLE_THREADED_COMPILER)
				lightrec_recompiler_remove(state->rec, block);

			pr_debug("Freeing outdated block at "PC_FMT"\n", block->pc);
			remove_from_code_lut(cache, block);
			lightrec_free_block(state, block);

			cache_lock(cache);
			prev = NULL;
			block = cache->lut[i];
		}
		cache_unlock(cache);
	}
}

void lightrec_remove_outdated_blocks(struct blockcache *cache,
				     const struct block *except)
{
	pr_info("Running out of code space. Cleaning block cache...\n");

	lightrec_free_blocks(cache, except, false);
}

void lightrec_invalidate_blocks_in_range(struct blockcache *cache,
					 u32 kaddr, u32 len)
{
	struct block *block;
	unsigned int i;
	u32 pc;

	(void)len;

	cache_lock(cache);
	for (i = 0; i < LUT_SIZE; i++) {
		for (block = cache->lut[i]; block; block = block->next) {
			pc = kunseg(block->pc);
			if (pc < kaddr && pc + (block->nb_ops << 2) > kaddr)
				remove_from_code_lut(cache, block);
		}
	}
	cache_unlock(cache);
}

void lightrec_free_all_blocks_except(struct blockcache *cache,
				     const struct block *except)
{
	lightrec_free_blocks(cache, except, true);
}

void lightrec_free_all_blocks(struct blockcache *cache)
{
	lightrec_free_blocks(cache, NULL, true);
}

void lightrec_free_block_cache(struct blockcache *cache)
{
	lightrec_free_all_blocks(cache);
#if LIGHTREC_THREADED_BUILT
	pthread_mutex_destroy(&cache->lock);
#endif
	lightrec_free(cache->state, MEM_FOR_LIGHTREC, sizeof(*cache), cache);
}

struct blockcache * lightrec_blockcache_init(struct lightrec_state *state)
{
	struct blockcache *cache;

	cache = lightrec_calloc(state, MEM_FOR_LIGHTREC, sizeof(*cache));
	if (!cache)
		return NULL;

#if LIGHTREC_THREADED_BUILT
	if (pthread_mutex_init(&cache->lock, NULL)) {
		lightrec_free(state, MEM_FOR_LIGHTREC, sizeof(*cache), cache);
		return NULL;
	}
#endif
	cache->state = state;

	return cache;
}

u32 lightrec_calculate_block_hash(const struct block *block)
{
	const u32 *code = block->code;
	u32 hash = 0xffffffff;
	unsigned int i;

	/* Jenkins one-at-a-time hash algorithm */
	for (i = 0; i < block->nb_ops; i++) {
		hash += *code++;
		hash += (hash << 10);
		hash ^= (hash >> 6);
	}

	hash += (hash << 3);
	hash ^= (hash >> 11);
	hash += (hash << 15);

	return hash;
}

static void lightrec_reset_lut_offset(struct lightrec_state *state, void *d)
{
	u32 pc = (u32)(uintptr_t) d;
	struct block *block;
	void *addr;

	block = lightrec_find_block(state->block_cache, pc);
	if (!block)
		return;

	if (block_has_flag(block, BLOCK_IS_DEAD))
		return;

	addr = block->function ?: state->get_next_block;
	lut_write(state, lut_offset(pc), addr);
}

bool lightrec_block_is_outdated(struct lightrec_state *state, struct block *block)
{
	u32 offset = lut_offset(block->pc);
	bool outdated;

	if (lut_read(state, offset))
		return false;

	outdated = block->hash != lightrec_calculate_block_hash(block);
	if (likely(!outdated)) {
		/* The block was marked as outdated, but the content is still
		 * the same */

		if (ENABLE_THREADED_COMPILER) {
			/*
			 * When compiling a block that covers ours, the threaded
			 * compiler will set the LUT entries of the various
			 * entry points. Therefore we cannot write the LUT here,
			 * as we would risk overwriting the new entry points.
			 * Leave it to the reaper to re-install the LUT entries.
			 */

			lightrec_reaper_add(state->reaper,
					    lightrec_reset_lut_offset,
					    (void *)(uintptr_t) block->pc);
		} else if (block->function) {
			lut_write(state, offset, block->function);
		} else {
			lut_write(state, offset, state->get_next_block);
		}
	}

	return outdated;
}
