// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors

// Scope is a published revision's two explicit 2-stage pair sources.
struct canon_pair {
    uint8_t key[2][8];
    uint32_t first, last;   // Recipes are linked by one-based indices.
};
struct canon_recipe {
    struct canon_recipe_hint hint;
    uint32_t next;
};
struct canon_recipe_key {
    uint32_t pair;
    uint16_t inst_locs;
    uint8_t active, nan_guard;
    uint8_t blend_fmt[8];
    uint64_t blend[8];
};
enum canon_result {
    CANON_COMPILED, CANON_MISSING, CANON_REFLECTION, CANON_INTERFACE, CANON_UNSUPPORTED,
    CANON_STOPPED, CANON_FAILED, CANON_RESULTS,
};
struct nvk_gfx_warm_plan {
    struct s2a_libpack *lp;
    struct s2a_direct_compile_context pc;
    struct nvk_driver_cache_status before;
    struct canon_pair *pairs;
    struct canon_recipe *recipes;
    size_t count, capacity, recipe_count, recipe_capacity, bad_rows, source_errors;
    size_t rows[CANON_ROW_COUNT], pairs_only, inst_recipes, blend_recipes, zero_rt_recipes;
    size_t drop_unwritten;
    int dcc;
    int (*stopping)(void *);
    void *user;
    _Atomic size_t results[CANON_RESULTS];
    _Atomic size_t zremap, nan_guard, nan_failed;
    _Atomic size_t recipe_built, recipe_unsupported, recipe_failed;
    uint64_t start, generation;
    uint8_t mark[32];
    char mark_dir[512];
    int finished, complete, requested;
};

static int canon_stopping(const struct nvk_gfx_warm_plan *plan) {
    return shader_stopped() || (plan->stopping && plan->stopping(plan->user));
}

static int canon_pair_row(const char *row, size_t length, uint8_t key[2][8]) {
    if (!length || row[0] == '#') return 0;
    if (length < 33 || (row[16] != '\t' && row[16] != ' ')) return -1;
    size_t next = 16;
    while (next < length && (row[next] == '\t' || row[next] == ' ')) ++next;
    return length == next + 16 && canon_unhex(row, key[0], 8) &&
           canon_unhex(row + next, key[1], 8) ? 1 : -1;
}

static int canon_pairs_open(const char *root, const char *file) {
    char path[PATH_MAX];
    const int n = snprintf(path, sizeof path, "%s/shaders/direct/%s", root, file);
    if (n < 0 || (size_t)n >= sizeof path) { errno = ENAMETOOLONG; return -1; }
    return s2a_installed_seed_open(path);
}

static uint32_t canon_pair_add(struct nvk_gfx_warm_plan *p, nvn_hmap *map, uint8_t key[2][8]) {
    uint32_t pair = (uint32_t)(uintptr_t)nvn_hm_get(map, key);
    if (pair) return pair;
    if (p->count == p->capacity) {
        const size_t capacity = p->capacity ? p->capacity * 2 : 256;
        struct canon_pair *next = realloc(p->pairs, capacity * sizeof *next);
        if (!next) return 0;
        p->pairs = next;
        p->capacity = capacity;
    }
    struct canon_pair *next = &p->pairs[p->count++];
    *next = (struct canon_pair){0};
    memcpy(next->key, key, sizeof next->key);
    pair = (uint32_t)p->count;
    nvn_hm_put(map, key, (void *)(uintptr_t)pair);
    return pair;
}

static uint16_t canon_vertex_mask(struct s2a_libpack *lp, nvn_hmap *map, const uint8_t key[8]) {
    uintptr_t cached = (uintptr_t)nvn_hm_get(map, key);
    if (cached) return (uint16_t)(cached - 1);
    struct canon_io io = {0};
    uint8_t *module = NULL;
    size_t bytes = 0;
    uint16_t mask = UINT16_MAX;
    if (s2a_libpack_get_base_spirv(lp, key, &module, &bytes) == S2A_LIBPACK_HIT) {
        const struct fd_stage stage = {.spirv = module, .spirv_bytes = bytes};
        if (canon_spirv_io(&stage, 0, &io)) {
            mask = 0;
            for (unsigned i = 0; i < 16; ++i)
                if (io.in[i].scalar) mask |= 1u << i;
        }
    }
    free(module);
    nvn_hm_put(map, key, (void *)(uintptr_t)(mask + 1u));
    return mask;
}

static int canon_recipe_add(struct nvk_gfx_warm_plan *p, nvn_hmap *map, uint32_t pair,
                            const struct canon_recipe_hint *hint) {
    struct canon_recipe_key key;
    memset(&key, 0, sizeof key);
    key.pair = pair;
    const unsigned active = canon_active_slots(hint);
    if (p->dcc) {
        key.inst_locs = hint->inst_locs;
        key.nan_guard = canon_nan_guard_slots(hint);
    } else {
        key.active = active;
        for (unsigned i = 0; i < 8; ++i) {
            if (!(hint->blend_en & active & (1u << i))) continue;
            const blend_st *b = &hint->blend[i];
            key.blend_fmt[i] = hint->cfmt[i];
            key.blend[i] = b->src_rgb | (uint64_t)b->dst_rgb << 7 | (uint64_t)b->src_a << 14 |
                           (uint64_t)b->dst_a << 21 | (uint64_t)b->eq_rgb << 28 | (uint64_t)b->eq_a << 31;
        }
    }
    if (nvn_hm_get(map, &key)) return 0;
    if (p->recipe_count == p->recipe_capacity) {
        const size_t capacity = p->recipe_capacity ? p->recipe_capacity * 2 : 256;
        struct canon_recipe *next = realloc(p->recipes, capacity * sizeof *next);
        if (!next) return -1;
        p->recipes = next;
        p->recipe_capacity = capacity;
    }
    p->recipes[p->recipe_count++] = (struct canon_recipe){.hint = *hint};
    const uint32_t index = (uint32_t)p->recipe_count;
    struct canon_pair *group = &p->pairs[pair - 1];
    if (group->last) p->recipes[group->last - 1].next = index;
    else group->first = index;
    group->last = index;
    nvn_hm_put(map, &key, (void *)(uintptr_t)index);
    p->inst_recipes += hint->inst_locs != 0;
    p->blend_recipes += (hint->blend_en & active) != 0;
    p->zero_rt_recipes += !active;
    return 1;
}

static int canon_drop_unwritten(struct canon_recipe_hint *hint) {
    int changed = 0;
    for (unsigned i = 0; i < 8; ++i) {
        if (!hint->cfmt[i] || (hint->chmask >> (4 * i) & 15u)) continue;
        hint->cfmt[i] = 0;
        hint->blend_en &= (uint8_t)~(1u << i);
        hint->blend[i] = (blend_st){0};
        changed = 1;
    }
    return changed;
}

static int canon_pairs_read(struct nvk_gfx_warm_plan *p, int fd, int manifest, nvn_hmap *pairs) {
    const size_t limit = manifest ? 128u << 20 : 16u << 20;
    struct stat st;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size > (off_t)limit) { close(fd); return 0; }
    FILE *f = fdopen(fd, "r");
    if (!f) { close(fd); return 0; }
    nvn_hmap recipes, vertex_masks;
    nvn_hm_init(&recipes, sizeof(struct canon_recipe_key));
    nvn_hm_init(&vertex_masks, 8);
    char *row = NULL;
    size_t row_cap = 0, consumed = 0;
    ssize_t len;
    int ok = 1;
    while (!canon_stopping(p) && (len = getline(&row, &row_cap, f)) >= 0) {
        consumed += len;
        if (consumed > limit) { ok = 0; break; }
        while (len && (row[len - 1] == '\r' || row[len - 1] == '\n' ||
                       (!manifest && (row[len - 1] == ' ' || row[len - 1] == '\t')))) --len;
        uint8_t key[2][8];
        struct canon_recipe_hint hint;
        if (!manifest) {
            const int parsed = canon_pair_row(row, (size_t)len, key);
            if (parsed < 0) p->bad_rows++;
            if (parsed <= 0) continue;
        } else {
            const enum canon_row result = canon_recipe_row(row, (size_t)len, key, &hint);
            p->rows[result]++;
            if (result == CANON_ROW_IGNORE || result == CANON_ROW_MALFORMED || result == CANON_ROW_VS_ONLY) continue;
            if (result != CANON_ROW_RECIPE) {
                if (!canon_pair_add(p, pairs, key)) { ok = 0; break; }
                continue;
            }
        }
        const uint32_t pair = canon_pair_add(p, pairs, key);
        if (!pair) { ok = 0; break; }
        if (!manifest) continue;
        if (hint.inst_locs) hint.inst_locs &= canon_vertex_mask(p->lp, &vertex_masks, key[0]);
        if (canon_recipe_add(p, &recipes, pair, &hint) < 0) { ok = 0; break; }
        if (!p->dcc && canon_drop_unwritten(&hint)) {
            const int added = canon_recipe_add(p, &recipes, pair, &hint);
            if (added < 0) { ok = 0; break; }
            p->drop_unwritten += added;
        }
    }
    ok = ok && feof(f) && !ferror(f) && !canon_stopping(p);
    free(recipes.slots);
    free(vertex_masks.slots);
    free(row);
    fclose(f);
    return ok;
}

static int canon_pair_compare(const void *a, const void *b) {
    const struct canon_pair *pa = a, *pb = b;
    return memcmp(pa->key, pb->key, sizeof pa->key);
}

static void canon_stats(const struct nvk_gfx_warm_plan *p, size_t after, int measured) {
    size_t r[CANON_RESULTS];
    for (unsigned i = 0; i < CANON_RESULTS; ++i) r[i] = atomic_load(&p->results[i]);
    size_t attempted = 0;
    for (unsigned i = 0; i < CANON_RESULTS; ++i) attempted += r[i];
    const size_t validated = r[CANON_COMPILED] + r[CANON_UNSUPPORTED] + r[CANON_FAILED];
    size_t fallback = 0;
    for (unsigned i = CANON_ROW_PASS_FLAGS; i < CANON_ROW_COUNT; ++i) fallback += p->rows[i];
    const size_t seen = fallback + p->rows[CANON_ROW_RECIPE] + p->rows[CANON_ROW_MALFORMED] + p->rows[CANON_ROW_VS_ONLY];
    char log[1100];
    snprintf(log, sizeof log,
             "libpack_gfx_canon warm candidates=%zu validated=%zu compiled=%zu skipped_keys=%zu skipped_missing=%zu "
             "skipped_stage_or_reflection=%zu skipped_interface=%zu skipped_unsupported=%zu skipped_stop=%zu pending=%zu "
             "failed=%zu compiled_nan_guard=%zu zremap=%zu nan_guard_failed=%zu wall_ms=%.1f plc_before=%zu plc_after=%zu plc_measured=%d "
             "r_rows_seen=%zu r_rows_kept=%zu r_rows_fallback=%zu pairs_only=%zu inst_recipes=%zu blend_recipes=%zu "
             "zero_rt_recipes=%zu unique_recipes=%zu drop_unwritten=%zu r_compiled=%zu r_unsupported=%zu r_failed=%zu "
             "r_malformed=%zu skipped_vs_only=%zu r_pass_flags=%zu r_adv_blend=%zu r_src1=%zu r_bad_blend=%zu "
             "r_format_class=%zu r_unmapped=%zu source_errors=%zu",
             p->count, validated, r[CANON_COMPILED], p->bad_rows, r[CANON_MISSING], r[CANON_REFLECTION],
             r[CANON_INTERFACE], r[CANON_UNSUPPORTED], r[CANON_STOPPED], p->count - attempted, r[CANON_FAILED],
             atomic_load(&p->nan_guard), atomic_load(&p->zremap), atomic_load(&p->nan_failed),
             (double)(now_ns() - p->start) / 1e6, p->before.live_bytes, after, measured, seen,
             p->rows[CANON_ROW_RECIPE], fallback, p->pairs_only, p->inst_recipes, p->blend_recipes,
             p->zero_rt_recipes, p->recipe_count, p->drop_unwritten, atomic_load(&p->recipe_built),
             atomic_load(&p->recipe_unsupported), atomic_load(&p->recipe_failed), p->rows[CANON_ROW_MALFORMED],
             p->rows[CANON_ROW_VS_ONLY], p->rows[CANON_ROW_PASS_FLAGS], p->rows[CANON_ROW_ADV_BLEND],
             p->rows[CANON_ROW_SRC1], p->rows[CANON_ROW_BAD_BLEND], p->rows[CANON_ROW_FORMAT_CLASS],
             p->rows[CANON_ROW_UNMAPPED], p->source_errors);
    nvn_plat_log(NVN_PLAT_LOG_INFO, "warm", log);
}

void nvk_gfx_warm_end(struct nvk_gfx_warm_plan *plan) {
    if (!plan) return;
    if (plan->count && !plan->finished) canon_stats(plan, 0, 0);
    s2a_libpack_close(plan->lp);
    free(plan->recipes);
    free(plan->pairs);
    free(plan);
}

int nvk_gfx_warm_begin(struct nvk_gfx_warm_plan **out, int (*stopping)(void *), void *user) {
    *out = NULL;
    if (!nvn_plat_flag("nvk_libpack_gfx_warm", 1) || nvn_plat_flag("no_libpack", 0) || shader_enter()) return 0;
    const char *root = getenv("S2A_SHADER_REVISION_ROOT");
    struct nvk_gfx_warm_plan *p = calloc(1, sizeof *p);
    if (!p) { shader_leave(); return 0; }
    p->start = now_ns();
    p->stopping = stopping;
    p->user = user;
    int pairs_fd = -1, manifest_fd = -1;
    if (!root || canon_stopping(p)) goto skip;
    pairs_fd = canon_pairs_open(root, "shader_pairs.tsv");
    const int pairs_missing = pairs_fd < 0 && errno == ENOENT;
    manifest_fd = canon_pairs_open(root, "pso_manifest.tsv");
    const int manifest_missing = manifest_fd < 0 && errno == ENOENT;
    p->source_errors = (pairs_fd < 0 && !pairs_missing) + (manifest_fd < 0 && !manifest_missing);
    if (pairs_fd < 0 && manifest_fd < 0) {
        nvn_plat_log(NVN_PLAT_LOG_INFO, "warm", p->source_errors
            ? "libpack_gfx_canon skipped=unreadable_inputs candidates=0"
            : "libpack_gfx_canon skipped=no_shader_pairs_or_manifest candidates=0");
        goto skip;
    }
    if (!nvn_gpu_vk_gfx_warm_supported()) {
        nvn_plat_log(NVN_PLAT_LOG_INFO, "warm", "libpack_gfx_canon skipped=shared_monolithic_cache_unavailable");
        goto skip;
    }
    if (s2a_direct_provider_compile_context(&p->pc) || !p->pc.profile_hash || !p->pc.translator_closure ||
        !nvn_gpu_vk_pipe_cache_status(&p->before, 0))
        goto skip;
    lp_warm_marker(p->mark_dir, p->mark, root, "libpack-gfx-canon", "nvk-libpack-gfx-canon-v4", &p->before, &p->pc);
    if (lp_warm_mark_hit(p->mark_dir, p->mark, &p->before)) {
        nvn_plat_log(NVN_PLAT_LOG_INFO, "warm", "libpack_gfx_canon complete=1 source=driver_cache built=0");
        goto skip;
    }
    char dir[1200];
    if (s2a_libpack_open_root(&p->lp, root, dir, sizeof dir, NULL, 0) != S2A_LIBPACK_ROOT_OPEN) goto skip;
    p->dcc = depth_clip_cap();
    nvn_hmap pairs;
    nvn_hm_init(&pairs, sizeof p->pairs[0].key);
    if (pairs_fd >= 0) p->source_errors += !canon_pairs_read(p, pairs_fd, 0, &pairs);
    pairs_fd = -1;
    if (manifest_fd >= 0) p->source_errors += !canon_pairs_read(p, manifest_fd, 1, &pairs);
    manifest_fd = -1;
    free(pairs.slots);
    struct nvk_driver_cache_status measured;
    if (canon_stopping(p) || !p->count || !nvn_gpu_vk_pipe_cache_status(&measured, 1) ||
        measured.epoch != p->before.epoch) goto skip;
    p->before.live_bytes = measured.live_bytes;
    for (size_t i = 0; i < p->count; ++i) p->pairs_only += !p->pairs[i].first;
    qsort(p->pairs, p->count, sizeof *p->pairs, canon_pair_compare);
    *out = p;
    shader_leave();
    return (int)p->count;
skip:
    if (pairs_fd >= 0) close(pairs_fd);
    if (manifest_fd >= 0) close(manifest_fd);
    nvk_gfx_warm_end(p);
    shader_leave();
    return 0;
}

static enum canon_result canon_compile(struct nvk_gfx_warm_plan *p, const struct canon_pair *pair) {
    if (canon_stopping(p)) return CANON_STOPPED;
    uint8_t key[6][8] = {{0}};
    memcpy(key, pair->key, sizeof pair->key);
    const int dcc = p->dcc;
    struct s2a_libpack_gfx gfx = {
        .topology = "Triangles", .profile_json = p->pc.profile_json, .profile_bytes = p->pc.profile_bytes,
        .storage_alignment = p->pc.storage_buffer_offset_alignment, .speculative = 1, .zremap = !dcc,
        .static_c0_reads = atomic_load_explicit(&g_libpack_c0_reads, memory_order_relaxed) != 0,
    };
    uint8_t *bytes = NULL;
    size_t size = 0;
    char why[192] = "";
    int got = s2a_libpack_program_v1(p->lp, key, 3, &gfx, p->pc.direct_abi, p->pc.profile_hash,
                                     p->pc.translator_closure, &bytes, &size, why, sizeof why);
    if (got == S2A_LIBPACK_REJECT && gfx.zremap && strstr(why, "vsdepth_") && !canon_stopping(p)) {
        // Some modules cannot be remapped. Their original variant can still warm zero-to-one draws.
        gfx.zremap = 0;
        why[0] = 0;
        got = s2a_libpack_program_v1(p->lp, key, 3, &gfx, p->pc.direct_abi, p->pc.profile_hash,
                                    p->pc.translator_closure, &bytes, &size, why, sizeof why);
    }
    if (got != S2A_LIBPACK_HIT) {
        free(bytes);
        const enum canon_result result = got == S2A_LIBPACK_MISS ? CANON_MISSING : CANON_REFLECTION;
        return result;
    }
    if (canon_stopping(p)) { free(bytes); return CANON_STOPPED; }
    nvn_gpu_pipe_desc desc;
    struct lp_build_options opt = {
        .canon = &desc, .c0_bound = nvn_plat_flag("nvk_c0_bound", 1) != 0,
        .fu_reflection = atomic_load_explicit(&g_fu_reflection, memory_order_relaxed),
    };
    const uint8_t unpublished[32] = {0};
    const struct s2a_source_entry_view views[RP_PROG_STAGES] = {{.key = key[0]}, {.key = key[1]}};
    struct entry *e = build_graphics(bytes, size, views, 3, unpublished, 1, &opt);
    free(bytes);
    enum canon_result result;
    if (canon_stopping(p)) result = CANON_STOPPED;
    else if (opt.canon_unproven) result = CANON_INTERFACE;
    else if (!e || e->failed || e->outputs_unknown || e->prog.layer_out || e->prog.adv_blend)
        result = CANON_REFLECTION;
    else {
        desc.st[0].sh = e->prog.sh[0];
        desc.st[1].sh = e->prog.sh[1];
        desc.clip_neg1 = (uint8_t)dcc;
        nvn_gpu_pipe_warm_scope(1);
        result = CANON_UNSUPPORTED;
        for (uint32_t index = pair->first; index; index = p->recipes[index - 1].next) {
            if (canon_stopping(p)) { result = CANON_STOPPED; break; }
            const struct canon_recipe_hint *hint = &p->recipes[index - 1].hint;
            nvn_gpu_pipe_desc exact = desc;
            if (!canon_apply_hint(&exact, hint, e->prog.color_out_mask)) {
                atomic_fetch_add(&p->recipe_unsupported, 1);
                continue;
            }
            const nvn_gpu_rc r = nvn_gpu_vk_gfx_warm_pipeline(&exact, 0, NULL);
            if (nvn_gpu_ok(r)) {
                atomic_fetch_add(&p->recipe_built, 1);
                result = CANON_COMPILED;
            } else if (r.code == NVN_GPU_E_STOPPED) {
                result = CANON_STOPPED;
                break;
            } else if (r.code == NVN_GPU_E_UNSUPPORTED || r.code == NVN_GPU_E_LAYOUT) {
                atomic_fetch_add(&p->recipe_unsupported, 1);
            } else {
                atomic_fetch_add(&p->recipe_failed, 1);
            }
        }
        if (result == CANON_UNSUPPORTED && !canon_stopping(p)) {
            const nvn_gpu_rc r = nvn_gpu_vk_gfx_warm_pipeline(&desc, 0, NULL);
            if (nvn_gpu_ok(r) && desc.cfmt[0] == NVN_FORMAT_RGBA8 && desc.chmask.mask == 0xf && !canon_stopping(p)) {
                desc.cfmt[0] = NVN_FORMAT_RGBA16F;
                desc.color.blend_en = 1;
                desc.blend[0] = (blend_st){.src_rgb = NVN_BLEND_FUNC_SRC_ALPHA, .dst_rgb = NVN_BLEND_FUNC_ONE_MINUS_SRC_ALPHA,
                    .src_a = NVN_BLEND_FUNC_ONE, .dst_a = NVN_BLEND_FUNC_ONE_MINUS_SRC_ALPHA,
                    .eq_rgb = NVN_BLEND_EQUATION_ADD, .eq_a = NVN_BLEND_EQUATION_ADD};
                const nvn_gpu_rc guard = nvn_gpu_vk_gfx_warm_pipeline(&desc, 1, NULL);
                if (nvn_gpu_ok(guard)) atomic_fetch_add(&p->nan_guard, 1);
                else if (guard.code != NVN_GPU_E_UNSUPPORTED && guard.code != NVN_GPU_E_STOPPED)
                    atomic_fetch_add(&p->nan_failed, 1);
            }
            result = nvn_gpu_ok(r) ? CANON_COMPILED : r.code == NVN_GPU_E_UNSUPPORTED || r.code == NVN_GPU_E_LAYOUT
                ? CANON_UNSUPPORTED : r.code == NVN_GPU_E_STOPPED ? CANON_STOPPED : CANON_FAILED;
        }
        if (canon_stopping(p)) result = CANON_STOPPED;
        if (result == CANON_COMPILED && gfx.zremap) atomic_fetch_add(&p->zremap, 1);
        nvn_gpu_pipe_warm_scope(0);
    }
    entry_free(e);
    return result;
}

void nvk_gfx_warm_build(struct nvk_gfx_warm_plan *p, size_t index) {
    if (!p || index >= p->count) return;
    if (shader_enter()) { atomic_fetch_add(&p->results[CANON_STOPPED], 1); return; }
    const enum canon_result result = canon_compile(p, &p->pairs[index]);
    atomic_fetch_add(&p->results[result], 1);
    shader_leave();
}

void nvk_gfx_warm_finished(struct nvk_gfx_warm_plan *p) {
    if (!p) return;
    struct nvk_driver_cache_status after = {0};
    const int measured = nvn_gpu_vk_pipe_cache_status(&after, 1);
    size_t attempted = 0;
    for (unsigned i = 0; i < CANON_RESULTS; ++i) attempted += atomic_load(&p->results[i]);
    p->generation = after.created;
    p->finished = 1;
    p->complete = measured && after.epoch == p->before.epoch && p->generation && attempted == p->count &&
        atomic_load(&p->results[CANON_COMPILED]) && !atomic_load(&p->results[CANON_FAILED]) &&
        !atomic_load(&p->nan_failed) && !atomic_load(&p->recipe_failed) &&
        !atomic_load(&p->results[CANON_STOPPED]) && after.live_bytes <= NVK_DRIVER_CACHE_MAX;
    canon_stats(p, after.live_bytes, measured);
    s2a_libpack_close(p->lp);
    p->lp = NULL;
    free(p->recipes);
    p->recipes = NULL;
    free(p->pairs);
    p->pairs = NULL;
}

void nvk_gfx_warm_persist(struct nvk_gfx_warm_plan *p) {
    if (!p || !p->complete || !p->mark_dir[0] || canon_stopping(p)) return;
    if (!p->requested) {
        p->requested = 1;
        nvn_gpu_vk_pipe_cache_flush(now_ns() + 250000000ull);
    }
    struct nvk_driver_cache_status cache = {0};
    if (canon_stopping(p) || !nvn_gpu_vk_pipe_cache_status(&cache, 0) ||
        !lp_warm_receipt_covers(&cache, p->before.epoch, p->generation))
        return;
    const int stored = s2a_program_cache_store(p->mark_dir, p->mark, cache.saved_digest,
                                               sizeof cache.saved_digest, NULL, 0) == 0;
    p->mark_dir[0] = 0;
    nvn_plat_log(stored ? NVN_PLAT_LOG_INFO : NVN_PLAT_LOG_WARN, "warm",
                 stored ? "libpack_gfx_canon complete=1 source=committed_driver_cache"
                        : "libpack_gfx_canon complete=0 reason=marker_write_failed");
}
