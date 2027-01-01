/*
 * Pure, freestanding modesty policy, wardrobe classification, full-outfit
 * snapshot restore, cache, mission-ped filter, and DualSense helpers.
 *
 * Compiled identically into both the freestanding PS5 x86-64 hook and host
 * unit/property tests (under ASan/UBSan).
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "gtavi_offsets.h"
#include "modest_abi.h"

#define MODEST_CACHE_SIZE     256u
#define MODEST_SNAP_MAX       256u
#define MODEST_SNAP_MAX_ITEMS 64u
#define MODEST_MAX_REM_LIST   16u

typedef struct {
    uint32_t key_hash;
    uint32_t pad;
    uint32_t count;
    uint32_t cap;
    const uint32_t *vals;
} WdTagGroup;

typedef struct {
    uint64_t key;
    uint32_t expire_tick;
    uint32_t pad;
} ModestCacheEntry;

typedef struct {
    ModestCacheEntry entries[MODEST_CACHE_SIZE];
    uint32_t pos;
} ModestCache;

/*
 * Complete pre-modification wardrobe snapshot.
 * Stores every original (item_hash, var_hash) on the ped (head, eyes, hair,
 * accessories, anatomy layers, clothes) so restoring reverts engine-pruned
 * anatomy/hair items and variants cleanly.
 */
typedef struct {
    uint32_t active;
    uint32_t pool_idx;
    uint32_t pool_sv;
    uint32_t orig_n;
    uint32_t is_protagonist; /* Lucia or Jason: never evicted, restored first */
    uint32_t orig_head;
    uint32_t orig_eyes;
    uint32_t orig_hair;
    uint32_t retry_after;    /* Tick before retrying distant/busy restore */
    uint32_t pad;
    CustomItem orig[MODEST_SNAP_MAX_ITEMS];
} OutfitSnap;

typedef struct {
    uint32_t item_hash;
    uint32_t var_hash;
    uint32_t cat_hash;
    uint32_t tag_bits; /* bit0=revealing_top, bit1=revealing_bot, bit2=full_revealing, bit3=swim_trunks */
} EvaluatedItem;

typedef struct {
    const EvaluatedItem *items;
    uint32_t item_count;
    uint32_t model_m204;
    uint32_t model_m208;
    bool is_lucia;
    bool male_modest_en;
    uint32_t lucia_mode;
    uint32_t strict;
    const CustomBlockEntry *custom_block;
    uint32_t custom_block_count;
} OutfitEvalInput;

typedef struct {
    bool is_male;
    bool is_female;
    bool need_top;
    bool need_bot;
    uint32_t orig_head;
    uint32_t orig_eyes;
    uint32_t orig_hair;
    uint32_t flags;
    uint32_t rem_n;
    uint32_t rem_list[MODEST_MAX_REM_LIST];
} OutfitEvalResult;

typedef struct {
    bool modest_toggle;
    bool content_action;
} PadEdges;

typedef struct {
    uint32_t name_hash;
    int16_t self_idx;
    int16_t parent_idx;
} AudioCatNode;

typedef bool (*ModestPoolAliveFn)(uint32_t pool_idx, uint32_t pool_sv, void *ctx);

/* Sorted JOAAT-32 binary search */
bool modest_hash_in_sorted(const uint32_t *arr, uint32_t n, uint32_t h);

/* Wardrobe category predicates */
bool modest_is_modest_base_top(uint32_t cat);
bool modest_is_modest_top(uint32_t cat);
bool modest_is_modest_bot(uint32_t cat);
bool modest_is_revealing_top(uint32_t cat, uint32_t strict);
bool modest_is_revealing_bot(uint32_t cat, uint32_t strict);
bool modest_is_swimsuit(uint32_t cat);

/* Tag metadata classifier (returns bit0=top, bit1=bot, bit2=full-body, bit3=swim_trunks) */
uint32_t modest_classify_tag_groups(const WdTagGroup *groups, uint16_t group_count,
                                    uint32_t cat, uint32_t strict);

/* Core outfit decision engine */
void modest_evaluate_outfit(const OutfitEvalInput *in, OutfitEvalResult *out);

/* Safety guards */
bool modest_is_mission_or_script_ped_fields(uintptr_t script_ext_ptr,
                                            uint32_t pop_word,
                                            uint8_t delete_flags);
bool modest_items_preserve_identity(const uint32_t *item_pairs, uint32_t count,
                                    uint32_t orig_head, uint32_t orig_eyes,
                                    uint32_t orig_hair);
void modest_check_category_coverage(const uint32_t *cats, uint32_t count,
                                    bool *has_upper, bool *has_lower);

/* Ring cache with wrap-around-safe tick expiry */
void modest_cache_reset(ModestCache *cache);
bool modest_cache_is_fresh(const ModestCache *cache, uint64_t key, uint32_t now_tick);
void modest_cache_set(ModestCache *cache, uint64_t key, uint32_t now_tick, uint32_t ttl_ticks);

/* Full original-outfit snapshot management & restore planner */
bool modest_snap_build_full(const CustomItem *pre, uint32_t pre_n,
                            uint32_t pool_idx, uint32_t pool_sv, bool is_protagonist,
                            uint32_t orig_head, uint32_t orig_eyes, uint32_t orig_hair,
                            OutfitSnap *out_snap);
uint32_t modest_snap_recount(const OutfitSnap *snaps, uint32_t snap_max);
void modest_snap_commit_full(OutfitSnap *snaps, uint32_t snap_max, uint32_t *evict_rr,
                             OutfitSnap *pending, ModestPoolAliveFn alive_fn, void *alive_ctx);
void modest_snap_plan_restore(const OutfitSnap *snap,
                              const CustomItem *cur, uint32_t cur_n,
                              uint32_t *out_rem, uint32_t max_rem, uint32_t *out_rem_n,
                              CustomItem *out_add, uint32_t max_add, uint32_t *out_add_n);

/* DualSense hotkey edge detector across 4 controller slots (L3+Down & R3+Left) */
void modest_pad_poll_edges(const uint32_t cur_buttons[GAME_PAD_COUNT],
                           uint32_t prev_buttons[GAME_PAD_COUNT],
                           PadEdges *out_edges);

/* Selective dialogue-only audio category filter */
bool modest_audio_cat_should_mute(const AudioCatNode *nodes, uint32_t count,
                                  uint32_t node_pos, uint32_t mute_mode);

/* Fast-forward blackout loop-wrap & timeout guard */
typedef enum {
    FASTFWD_CONTINUE        = 0u,
    FASTFWD_RESTORE_RATE_1X = 1u,
    FASTFWD_ABORT_BLACKOUT  = 2u,
} ModestFastFwdAction;

ModestFastFwdAction modest_fastfwd_evaluate(uint32_t elapsed_ticks,
                                            float cur_time,
                                            float max_time_seen,
                                            bool rate_restored,
                                            uint32_t rate_restored_elapsed);

/* Nearest-first NPC scan priority queue (fixed-size ascending sort by dist_sq) */
typedef struct {
    uint32_t pool_idx;
    uint32_t pool_sv;
    uint64_t cache_key;
    uintptr_t ped;
    float dist_sq;
} ModestScanCand;

void modest_nearest_insert(ModestScanCand *best, uint32_t *count, uint32_t max_n,
                           const ModestScanCand *cand);
