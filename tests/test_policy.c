/*
 * Host unit and property test suite for ModestDresser v1.0.4 core policy,
 * ABI layout, sheer/mesh tags, custom blocklist, full-outfit snapshot restore,
 * wrap-around cache, and DualSense controls.
 */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "gtavi_offsets.h"
#include "mature_hashes.h"
#include "modest_abi.h"
#include "modest_policy.h"

static int g_tests_run = 0;

#define RUN_TEST(fn)                     \
    do {                                 \
        fn();                            \
        g_tests_run++;                   \
        printf("  [PASS] %s\n", #fn);    \
    } while (0)

static void verify_sorted_unique_table(const uint32_t *arr, size_t n, const char *name) {
    assert(n > 0);
    for (size_t i = 0; i < n; ++i) {
        if (arr[i] == 0u) {
            fprintf(stderr, "Zero hash found in %s[%zu]\n", name, i);
            assert(arr[i] != 0u);
        }
        if (i > 0 && arr[i - 1] >= arr[i]) {
            fprintf(stderr, "Unsorted/duplicate hash in %s at %zu: 0x%08x >= 0x%08x\n",
                    name, i, arr[i - 1], arr[i]);
            assert(arr[i - 1] < arr[i]);
        }
        assert(modest_hash_in_sorted(arr, (uint32_t)n, arr[i]));
    }
    assert(!modest_hash_in_sorted(arr, (uint32_t)n, 0u));
    assert(!modest_hash_in_sorted(arr, (uint32_t)n, 0x00000001u));
    assert(!modest_hash_in_sorted(arr, (uint32_t)n, 0xFFFFFFFFu));
}

static void test_abi_layout(void) {
    assert(sizeof(ModestCtrl) == 0x640u);
    assert(offsetof(ModestCtrl, magic) == 0x000u);
    assert(offsetof(ModestCtrl, mode) == 0x004u);
    assert(offsetof(ModestCtrl, strict) == 0x008u);
    assert(offsetof(ModestCtrl, radius_sq) == 0x00cu);
    assert(offsetof(ModestCtrl, ticks) == 0x038u);
    assert(offsetof(ModestCtrl, clear_cache) == 0x07cu);
    assert(offsetof(ModestCtrl, lucia_mode) == 0x38cu);
    assert(offsetof(ModestCtrl, lucia_preset) == 0x3d0u);
    assert(offsetof(ModestCtrl, toggle_seq) == 0x3d8u);
    assert(offsetof(ModestCtrl, pad_toggle_en) == 0x3dcu);
    assert(offsetof(ModestCtrl, restored_ok) == 0x3e0u);
    assert(offsetof(ModestCtrl, snap_count) == 0x3e4u);
    assert(offsetof(ModestCtrl, abi_version) == 0x3e8u);
    assert(offsetof(ModestCtrl, last_toast_id) == 0x3f4u);
    assert(offsetof(ModestCtrl, content_filter_en) == 0x3f8u);
    assert(offsetof(ModestCtrl, romance_mode) == 0x418u);
    assert(offsetof(ModestCtrl, male_modest_en) == 0x428u);
    assert(offsetof(ModestCtrl, anim_mode) == 0x42cu);
    assert(offsetof(ModestCtrl, parallel_jobs) == 0x430u);
    assert(offsetof(ModestCtrl, block_count) == 0x434u);
    assert(offsetof(ModestCtrl, custom_block) == 0x438u);
}

static void test_hash_tables_sorted_and_unique(void) {
    verify_sorted_unique_table(kMatureSceneHashes, MATURE_SCENE_HASH_COUNT, "kMatureSceneHashes");
    verify_sorted_unique_table(kMatureScenarioHashes, MATURE_SCENARIO_HASH_COUNT, "kMatureScenarioHashes");
    verify_sorted_unique_table(kMatureClipDictHashes, MATURE_CLIP_DICT_COUNT, "kMatureClipDictHashes");
    verify_sorted_unique_table(kRomanceSceneHashes, ROMANCE_SCENE_HASH_COUNT, "kRomanceSceneHashes");
    verify_sorted_unique_table(kRomanceClipDictHashes, ROMANCE_CLIP_DICT_COUNT, "kRomanceClipDictHashes");

    uint32_t single[1] = { 0x12345678u };
    assert(!modest_hash_in_sorted(NULL, 1u, 0x12345678u));
    assert(!modest_hash_in_sorted(single, 0u, 0x12345678u));
    assert(modest_hash_in_sorted(single, 1u, 0x12345678u));
    assert(!modest_hash_in_sorted(single, 1u, 0x12345677u));
    assert(!modest_hash_in_sorted(single, 1u, 0x12345679u));
}

static void test_category_predicates(void) {
    assert(modest_is_modest_base_top(CAT_TSHIRTS));
    assert(modest_is_modest_base_top(CAT_HOODIES));
    assert(!modest_is_modest_base_top(CAT_JACKETS));
    assert(modest_is_modest_top(CAT_JACKETS));
    assert(modest_is_modest_top(CAT_COATS));
    assert(modest_is_modest_bot(CAT_PANTS));
    assert(!modest_is_modest_bot(CAT_SHORTS));

    assert(modest_is_revealing_top(CAT_BRAS, 0u));
    assert(modest_is_revealing_top(CAT_LINGERIE, 0u));
    assert(!modest_is_revealing_top(CAT_TANK_TOPS, 0u));
    assert(modest_is_revealing_top(CAT_TANK_TOPS, MODEST_STRICT_CROPS_TANKS));

    assert(modest_is_revealing_bot(CAT_UNDERWEAR, 0u));
    assert(!modest_is_revealing_bot(CAT_SHORTS, MODEST_STRICT_CROPS_TANKS));
    assert(modest_is_revealing_bot(CAT_SHORTS, MODEST_STRICT_SHORTS_SKIRT));
    assert(modest_is_revealing_bot(CAT_SKIRTS, MODEST_STRICT_SHORTS_SKIRT));
    assert(modest_is_swimsuit(CAT_SWIMSUITS));
    assert(modest_is_swimsuit(CAT_BODYSUIT));
}

static void test_tag_group_classification(void) {
    assert(modest_classify_tag_groups(NULL, 1u, CAT_TSHIRTS, 1u) == 0u);

    uint32_t v_bikini[1] = { TAG_BIKINI };
    WdTagGroup g_bikini = { 0, 0, 1u, 1u, v_bikini };
    assert(modest_classify_tag_groups(&g_bikini, 1u, CAT_TSHIRTS, 0u) == 4u);

    uint32_t v_swim[1] = { TAG_SWIM };
    WdTagGroup g_swim = { 0, 0, 1u, 1u, v_swim };
    assert(modest_classify_tag_groups(&g_swim, 1u, CAT_SHORTS, 0u) == 12u);
    assert(modest_classify_tag_groups(&g_swim, 1u, CAT_TSHIRTS, 0u) == 4u);

    /* Sheer / mesh / cutout tags */
    uint32_t v_mesh[1] = { TAG_MESH };
    WdTagGroup g_mesh = { 0, 0, 1u, 1u, v_mesh };
    assert(modest_classify_tag_groups(&g_mesh, 1u, CAT_TSHIRTS, 0u) == 1u);
    assert(modest_classify_tag_groups(&g_mesh, 1u, CAT_DRESSES, 0u) == 3u);
    assert(modest_classify_tag_groups(&g_mesh, 1u, CAT_PANTS, 0u) == 2u);

    uint32_t v_sheer[1] = { TAG_SHEER };
    WdTagGroup g_sheer = { 0, 0, 1u, 1u, v_sheer };
    assert(modest_classify_tag_groups(&g_sheer, 1u, CAT_SHIRTS, 0u) == 1u);

    uint32_t v_micro[1] = { TAG_MICRO };
    WdTagGroup g_micro = { 0, 0, 1u, 1u, v_micro };
    assert(modest_classify_tag_groups(&g_micro, 1u, CAT_SKIRTS, 0u) == 2u);

    uint32_t v_crop[1] = { TAG_CROPPED };
    WdTagGroup g_crop = { 0, 0, 1u, 1u, v_crop };
    assert(modest_classify_tag_groups(&g_crop, 1u, CAT_TSHIRTS, 0u) == 0u);
    assert(modest_classify_tag_groups(&g_crop, 1u, CAT_TSHIRTS, MODEST_STRICT_CROPS_TANKS) == 1u);
    assert(modest_classify_tag_groups(&g_crop, 1u, CAT_PANTS, MODEST_STRICT_CROPS_TANKS) == 0u);
}

static void test_outfit_evaluation_rules(void) {
    /* 1. Modestly dressed female NPC (including 3-layer: bra + tshirt + open jacket) */
    EvaluatedItem layered_npc[] = {
        { 0x1001u, 0, CAT_HEADS, 0 },
        { 0x1002u, 0, CAT_EYES, 0 },
        { 0x1003u, 0, CAT_HAIR_STYLES, 0 },
        { 0x3002u, 0, CAT_BRAS, 0 },
        { 0x2001u, 0, CAT_TSHIRTS, 0 },
        { 0x3001u, 0, CAT_JACKETS, 0 },
        { 0x2002u, 0, CAT_PANTS, 0 },
    };
    OutfitEvalInput in1 = {
        .items = layered_npc, .item_count = 7u,
        .model_m204 = MODEL_FEMALE_204, .model_m208 = MODEL_FEMALE_208,
        .is_lucia = false, .male_modest_en = true,
        .lucia_mode = LUCIA_MODE_MODEST_GUARD, .strict = MODEST_STRICT_CROPS_TANKS,
        .custom_block = NULL, .custom_block_count = 0u,
    };
    OutfitEvalResult out1;
    modest_evaluate_outfit(&in1, &out1);
    assert(out1.is_female && !out1.is_male);
    assert(!out1.need_top && !out1.need_bot);

    /* 2. Open jacket over bra WITHOUT a closed base shirt MUST trigger need_top */
    EvaluatedItem open_jacket_over_bra[] = {
        { 0x1001u, 0, CAT_HEADS, 0 },
        { 0x1002u, 0, CAT_EYES, 0 },
        { 0x3001u, 0, CAT_JACKETS, 0 },
        { 0x3002u, 0, CAT_BRAS, 0 },
        { 0x2002u, 0, CAT_PANTS, 0 },
    };
    OutfitEvalInput in2 = in1;
    in2.items = open_jacket_over_bra;
    in2.item_count = 5u;
    OutfitEvalResult out2;
    modest_evaluate_outfit(&in2, &out2);
    assert(out2.need_top && !out2.need_bot);

    /* 3. Custom Blocklist forces replacement even on an untagged T-shirt */
    EvaluatedItem untagged_mesh[] = {
        { 0x1001u, 0, CAT_HEADS, 0 },
        { 0x1002u, 0, CAT_EYES, 0 },
        { 0x99998888u, 0, CAT_TSHIRTS, 0 },
        { 0x2002u, 0, CAT_PANTS, 0 },
    };
    CustomBlockEntry blk[1] = { { 0x99998888u, CAT_TSHIRTS, BLOCK_KIND_TOP, 0u } };
    OutfitEvalInput in_blk = in1;
    in_blk.items = untagged_mesh;
    in_blk.item_count = 4u;
    in_blk.custom_block = blk;
    in_blk.custom_block_count = 1u;
    OutfitEvalResult out_blk;
    modest_evaluate_outfit(&in_blk, &out_blk);
    assert(out_blk.need_top && !out_blk.need_bot);
    assert(out_blk.rem_n == 1u && out_blk.rem_list[0] == 0x99998888u);

    /* 4. Base body underlayers (CAT_BASE_TOPS / CAT_BASE_BOTTOMS) are flagged but NEVER stripped */
    EvaluatedItem base_nude[] = {
        { 0x1001u, 0, CAT_HEADS, 0 },
        { 0x1002u, 0, CAT_EYES, 0 },
        { 0x7777u, 0, CAT_BASE_TOPS, 0 },
        { 0x8888u, 0, CAT_BASE_BOTTOMS, 0 },
    };
    OutfitEvalInput in_base = in1;
    in_base.items = base_nude;
    in_base.item_count = 4u;
    OutfitEvalResult out_base;
    modest_evaluate_outfit(&in_base, &out_base);
    assert(out_base.need_top && out_base.need_bot);
    assert(out_base.rem_n == 0u);

    /* 5. Male NPC: bottoms-only when enabled, completely ignored when male_modest_en == false */
    OutfitEvalInput in_m = in1;
    in_m.items = base_nude;
    in_m.item_count = 4u;
    in_m.model_m204 = MODEL_MALE_204;
    in_m.model_m208 = MODEL_MALE_208;
    OutfitEvalResult out_m;
    modest_evaluate_outfit(&in_m, &out_m);
    assert(out_m.is_male && !out_m.need_top && out_m.need_bot && out_m.rem_n == 0u);

    in_m.male_modest_en = false;
    modest_evaluate_outfit(&in_m, &out_m);
    assert(out_m.is_male && !out_m.need_top && !out_m.need_bot);
}

static bool fake_all_alive(uint32_t idx, uint32_t sv, void *ctx) {
    (void)idx; (void)sv; (void)ctx; return true;
}

static void test_full_snapshot_and_restore_planner(void) {
    /*
     * Simulates a nude NPC with head, eyes, hair, nipples/genitals (0xAA01, 0xAA02),
     * and an accessory (0xBB01). After GTA VI streams clothes (0xCC01, 0xCC02),
     * the engine silently prunes 0xAA01, 0xAA02 and changes hair variant!
     */
    CustomItem orig[] = {
        { 0x1001u, 0x44e21c90u }, /* head */
        { 0x1002u, 0x44e21c90u }, /* eyes */
        { 0x1003u, 0x11111111u }, /* hair + original variant */
        { 0xAA01u, 0x44e21c90u }, /* anatomy part 1 (e.g. nipples/genitals) */
        { 0xAA02u, 0x22222222u }, /* anatomy part 2 */
        { 0xBB01u, 0x44e21c90u }, /* accessory */
    };
    OutfitSnap snap;
    assert(modest_snap_build_full(orig, 6u, 10u, 0x555u, false, 0x1001u, 0x1002u, 0x1003u, &snap));
    assert(snap.orig_n == 6u);

    OutfitSnap table[4];
    memset(table, 0, sizeof(table));
    uint32_t rr = 0u;
    modest_snap_commit_full(table, 4u, &rr, &snap, fake_all_alive, NULL);
    assert(modest_snap_recount(table, 4u) == 1u);

    /* Second dress on same ped MUST keep the original pre-mod snapshot intact */
    CustomItem modded[] = {
        { 0x1001u, 0x44e21c90u },
        { 0x1002u, 0x44e21c90u },
        { 0x1003u, 0x99999999u }, /* engine changed hair variant */
        { 0xBB01u, 0x44e21c90u },
        { 0xCC01u, 0x44e21c90u }, /* added shirt */
        { 0xCC02u, 0x44e21c90u }, /* added pants */
    };
    OutfitSnap snap2;
    assert(modest_snap_build_full(modded, 6u, 10u, 0x555u, false, 0x1001u, 0x1002u, 0x1003u, &snap2));
    modest_snap_commit_full(table, 4u, &rr, &snap2, fake_all_alive, NULL);
    assert(table[0].orig_n == 6u);
    assert(table[0].orig[3].item_hash == 0xAA01u);

    /* Plan restore: must remove 0xCC01 & 0xCC02, and re-add hair (orig var), 0xAA01, and 0xAA02 */
    uint32_t rem[16];
    uint32_t rem_n = 0u;
    CustomItem add[16];
    uint32_t add_n = 0u;
    modest_snap_plan_restore(&table[0], modded, 6u, rem, 16u, &rem_n, add, 16u, &add_n);
    assert(rem_n == 2u && rem[0] == 0xCC01u && rem[1] == 0xCC02u);
    assert(add_n == 3u);
    assert(add[0].item_hash == 0x1003u && add[0].var_hash == 0x11111111u);
    assert(add[1].item_hash == 0xAA01u);
    assert(add[2].item_hash == 0xAA02u && add[2].var_hash == 0x22222222u);

    /* When live matches orig exactly, restore is a clean no-op */
    modest_snap_plan_restore(&table[0], orig, 6u, rem, 16u, &rem_n, add, 16u, &add_n);
    assert(rem_n == 0u && add_n == 0u);
}

static void test_dualsense_edge_detection(void) {
    uint32_t prev[GAME_PAD_COUNT] = { 0, 0, 0, 0 };
    uint32_t cur[GAME_PAD_COUNT] = { 0, 0, 0, 0 };
    PadEdges e;

    cur[0] = PAD_L3 | PAD_DPAD_DOWN;
    modest_pad_poll_edges(cur, prev, &e);
    assert(e.modest_toggle && !e.content_action);

    modest_pad_poll_edges(cur, prev, &e);
    assert(!e.modest_toggle && !e.content_action);

    cur[0] = PAD_R3 | PAD_DPAD_LEFT;
    modest_pad_poll_edges(cur, prev, &e);
    assert(!e.modest_toggle && e.content_action);

    cur[0] = PAD_R3 | PAD_DPAD_RIGHT | PAD_DPAD_DOWN;
    modest_pad_poll_edges(cur, prev, &e);
    assert(!e.modest_toggle && !e.content_action);
}

static void test_cache_and_nearest(void) {
    ModestCache cache;
    modest_cache_reset(&cache);
    modest_cache_set(&cache, 0xBEEFu, 0xFFFFFFF0u, 0x40u);
    assert(modest_cache_is_fresh(&cache, 0xBEEFu, 0x00000010u));
    assert(!modest_cache_is_fresh(&cache, 0xBEEFu, 0x00000030u));

    ModestScanCand best[4];
    uint32_t count = 0u;
    const float dists[] = { 900.0f, 100.0f, 400.0f, 25.0f, 1600.0f, 9.0f };
    for (uint32_t i = 0u; i < 6u; ++i) {
        ModestScanCand c = { i, 0x100u + i, i + 1u, (uintptr_t)(0x1000u + i * 0x100u), dists[i] };
        modest_nearest_insert(best, &count, 4u, &c);
    }
    assert(count == 4u);
    assert(best[0].dist_sq == 9.0f && best[1].dist_sq == 25.0f &&
           best[2].dist_sq == 100.0f && best[3].dist_sq == 400.0f);
}

int main(void) {
    printf("Running ModestDresser v1.0.4 C policy & ABI tests...\n");
    RUN_TEST(test_abi_layout);
    RUN_TEST(test_hash_tables_sorted_and_unique);
    RUN_TEST(test_category_predicates);
    RUN_TEST(test_tag_group_classification);
    RUN_TEST(test_outfit_evaluation_rules);
    RUN_TEST(test_full_snapshot_and_restore_planner);
    RUN_TEST(test_dualsense_edge_detection);
    RUN_TEST(test_cache_and_nearest);
    printf("All %d C tests passed.\n", g_tests_run);
    return 0;
}
