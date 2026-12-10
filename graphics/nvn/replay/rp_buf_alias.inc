// SPDX-License-Identifier: Apache-2.0
// 对齐 MapVirtual 的连续物理段。保留原虚拟 run 供宿主读和不连续映射使用。
// g_bmu 保护。物理池销毁时按 pool 撤记录，虚拟池改映射时按 [lo,hi) 切记录。
struct buf_alias { uint64_t lo, hi, phys, pool; };
static struct buf_alias *aliases;
static size_t alias_count, alias_cap;
static int aliases_live;
static uint64_t g_alias_min, g_alias_max;
static unsigned g_alias_bounds_seq;
// 别名表代际：表一变就推进。buf_address 的 64 格直接映射备忘据此整体失效，池指针 / 映射区被复用时不会答旧物理地址。
static uint64_t g_alias_gen = 1;
static inline void alias_gen_bump(void) { __atomic_add_fetch(&g_alias_gen, 1, __ATOMIC_RELEASE); }
static size_t alias_search(const struct buf_alias *a, size_t n, uint64_t addr) {
    size_t lo = 0, hi = n;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (a[mid].hi <= addr) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}
static size_t alias_lower_bound(uint64_t addr) { return alias_search(aliases, alias_count, addr); }
// 写者在 g_bmu 下发布不可变副本。换下的副本直接进待回收链，到下一次开提交
// （rp_buf_hold_begin → alias_reap）才检查读者；链节点随副本分配，收尾不分配也不会漏记。
struct alias_snap { struct alias_snap *next; size_t n; struct buf_alias a[]; };
static uintptr_t g_alias_pub;   // 0：副本不可用，回落锁内
static struct alias_snap *g_alias_deferred;
static uint64_t g_alias_snap_freed;
uint64_t rp_alias_snap_freed(void) { return g_alias_snap_freed; }   // 用例：已回收的旧副本数

// 每个读者只写自己的保护槽。登记表只在首次查找、线程退出、收割旧会话时加锁。
struct alias_reader { struct alias_reader *next; uintptr_t protected; };
static pthread_mutex_t g_alias_reader_mu = PTHREAD_MUTEX_INITIALIZER;
static struct alias_reader *g_alias_readers;
static pthread_once_t g_alias_reader_once = PTHREAD_ONCE_INIT;
static pthread_key_t g_alias_reader_key;
static int g_alias_reader_ready;
static _Thread_local struct alias_reader *t_alias_reader;

static void alias_reader_drop(void *ptr) {
    struct alias_reader *r = ptr;
    pthread_mutex_lock(&g_alias_reader_mu);
    struct alias_reader **p = &g_alias_readers;
    while (*p && *p != r) p = &(*p)->next;
    if (*p) *p = r->next;
    pthread_mutex_unlock(&g_alias_reader_mu);
    if (t_alias_reader == r) t_alias_reader = NULL;   // 线程退出后可能还有 TLS 析构再进 buf_address：不再碰已释放的节点
    free(r);
}
static void alias_reader_init(void) {
    g_alias_reader_ready = pthread_key_create(&g_alias_reader_key, alias_reader_drop) == 0;
}
static struct alias_reader *alias_reader_add(void) {
    if (pthread_once(&g_alias_reader_once, alias_reader_init) || !g_alias_reader_ready) return NULL;
    struct alias_reader *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    if (pthread_setspecific(g_alias_reader_key, r)) { free(r); return NULL; }
    pthread_mutex_lock(&g_alias_reader_mu);
    r->next = g_alias_readers;
    g_alias_readers = r;
    pthread_mutex_unlock(&g_alias_reader_mu);
    t_alias_reader = r;
    return r;
}

static void alias_exchange(struct alias_snap *s) {   // 持 g_bmu
    struct alias_snap *old = (struct alias_snap *)__atomic_exchange_n(&g_alias_pub, (uintptr_t)s, __ATOMIC_SEQ_CST);
    if (old) { old->next = g_alias_deferred; g_alias_deferred = old; }   // 下一次开提交时查读者回收
}
// 用例钩子：在「新副本已发布、代际尚未推进」的窗口里被调用（持 g_bmu，钩子里不许再取 g_bmu）。
//   生产里恒为 NULL。别名备忘的命中只比代际不够——这个窗口里表已换、代际还没动，会答出已被替换的物理地址。
void (*rp_alias_pub_hook)(void);
static void alias_publish(struct alias_snap *s) {   // 持 g_bmu
    const unsigned seq = __atomic_load_n(&g_alias_bounds_seq, __ATOMIC_RELAXED);
    __atomic_store_n(&g_alias_bounds_seq, seq + 1, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    alias_exchange(s);   // 分配失败发布 0：锁内表仍是真值
    if (rp_alias_pub_hook) rp_alias_pub_hook();
    alias_gen_bump();    // 拿到新代际的读者一定看得到新副本
    __atomic_store_n(&g_alias_min, alias_count ? aliases[0].lo : 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_alias_max, alias_count ? aliases[alias_count - 1].hi : 0, __ATOMIC_RELAXED);
    __atomic_store_n(&aliases_live, alias_count != 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_alias_bounds_seq, seq + 2, __ATOMIC_RELEASE);
}
static void alias_pub(void) {   // 持 g_bmu
    struct alias_snap *s = NULL;
    if (alias_count && alias_count <= (SIZE_MAX - sizeof *s) / sizeof *aliases) {
        s = malloc(sizeof *s + alias_count * sizeof *aliases);
        if (s) { s->n = alias_count; memcpy(s->a, aliases, alias_count * sizeof *aliases); }
    }
    alias_publish(s);
}
static void alias_pub_reset(void) { alias_publish(NULL); }   // 收尾只撤发布，旧副本留到下一次检查读者
static void alias_reap(void) {   // 持 g_bmu：下一次开提交后，仍被读者保护的副本留待再查
    if (!g_alias_deferred) return;
    pthread_mutex_lock(&g_alias_reader_mu);
    struct alias_snap **p = &g_alias_deferred;
    while (*p) {
        struct alias_snap *s = *p;
        struct alias_reader *r = g_alias_readers;
        while (r && __atomic_load_n(&r->protected, __ATOMIC_SEQ_CST) != (uintptr_t)s) r = r->next;
        if (r) p = &s->next;
        else { *p = s->next; free(s); g_alias_snap_freed++; }
    }
    pthread_mutex_unlock(&g_alias_reader_mu);
}
// 别名发布过程中不能使用旧包络。包络外的普通地址只读这几个原子量，不访问线程局部备忘。
static int alias_outside(uint64_t addr, uint64_t len) {
    const unsigned seq = __atomic_load_n(&g_alias_bounds_seq, __ATOMIC_ACQUIRE);
    if (seq & 1) return 0;
    const uint64_t min = __atomic_load_n(&g_alias_min, __ATOMIC_RELAXED);
    const uint64_t max = __atomic_load_n(&g_alias_max, __ATOMIC_RELAXED);
    if (addr < max && (addr >= min || min - addr < len)) return 0;
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    return seq == __atomic_load_n(&g_alias_bounds_seq, __ATOMIC_RELAXED);
}

// 64 格按查询页散列，先查最近一格。同一映射或空洞内换地址、换长度也可命中。
// 代际与副本指针都要相等：副本可能已换、代际尚未推进，释放的副本地址也可复用。
enum { ALIAS_MEMO_N = 64 };
struct alias_memo_ent { uint64_t lo, hi, phys, gen; uintptr_t pub; };   // phys=0 表示空洞
static _Thread_local struct {
    uint64_t hits, lookups;
    unsigned last;
    struct alias_memo_ent e[ALIAS_MEMO_N];
} g_alias_memo;
static unsigned alias_memo_slot(uint64_t addr) {
    const uint64_t hash = (addr >> 12) * UINT64_C(0x9E3779B97F4A7C15);
    return (unsigned)(hash >> 58);
}
static int alias_memo_hit(const struct alias_memo_ent *e, uint64_t addr, uint64_t len, uint64_t gen, uintptr_t pub) {
    return e->gen == gen && e->pub == pub && addr >= e->lo && addr < e->hi && len <= e->hi - addr;
}
static const struct alias_memo_ent *alias_memo_lookup(uint64_t addr, uint64_t len, uint64_t gen, uintptr_t pub) {
    if (!pub) return NULL;
    const struct alias_memo_ent *last = &g_alias_memo.e[g_alias_memo.last];
    if (alias_memo_hit(last, addr, len, gen, pub)) return last;
    const struct alias_memo_ent *e = &g_alias_memo.e[alias_memo_slot(addr)];
    return e != last && alias_memo_hit(e, addr, len, gen, pub) ? e : NULL;
}
static uint64_t alias_memo_address(const struct alias_memo_ent *e, uint64_t addr) {
    return e->phys ? e->phys + (addr - e->lo) : addr;
}
static void alias_memo_remember(uint64_t addr, const struct alias_memo_ent *e) {
    if (!e->pub || e->lo == e->hi) return;
    const unsigned i = alias_memo_slot(addr);
    g_alias_memo.e[i] = *e;
    g_alias_memo.last = i;
}
static uint64_t alias_resolve(const struct buf_alias *a, size_t n, uint64_t addr, uint64_t len,
                              struct alias_memo_ent *e) {
    const size_t i = alias_search(a, n, addr);
    if (i < n && a[i].lo <= addr) {
        e->lo = a[i].lo; e->hi = a[i].hi; e->phys = a[i].phys;
        if (len <= e->hi - addr) return alias_memo_address(e, addr);
    } else if (i && i < n) {
        e->lo = a[i - 1].hi; e->hi = a[i].lo;
    }
    return addr;
}
void rp_alias_memo_stats(uint64_t *hits, uint64_t *lookups) { if (hits) *hits = g_alias_memo.hits; if (lookups) *lookups = g_alias_memo.lookups; }
void rp_alias_memo_test_reset(void) { memset(&g_alias_memo, 0, sizeof g_alias_memo); }
int rp_alias_memo_probe(uint64_t addr, uint64_t len) {
    const uintptr_t pub = __atomic_load_n(&g_alias_pub, __ATOMIC_ACQUIRE);
    const uint64_t gen = __atomic_load_n(&g_alias_gen, __ATOMIC_ACQUIRE);
    return alias_memo_lookup(addr, len, gen, pub) != NULL;
}
static uint64_t buf_address(uint64_t addr, uint64_t len) {
    if (!__atomic_load_n(&aliases_live, __ATOMIC_ACQUIRE) || alias_outside(addr, len)) return addr;
    const uintptr_t pub0 = __atomic_load_n(&g_alias_pub, __ATOMIC_ACQUIRE);
    const uint64_t gen = __atomic_load_n(&g_alias_gen, __ATOMIC_ACQUIRE);
    g_alias_memo.lookups++;
    const struct alias_memo_ent *hit = alias_memo_lookup(addr, len, gen, pub0);
    if (hit) {
        g_alias_memo.last = (unsigned)(hit - g_alias_memo.e);
        g_alias_memo.hits++;
        return alias_memo_address(hit, addr);
    }
    struct alias_reader *r = t_alias_reader ? t_alias_reader : alias_reader_add();
    if (r) {
        // 先保护再复读。在同一个 SC 次序中，回收者先撤发布、再查读者槽。
        // 查槽时若没看见本读者，复读就不能再用已经撤下的副本。
        uintptr_t token;
        do {
            token = __atomic_load_n(&g_alias_pub, __ATOMIC_SEQ_CST);
            __atomic_store_n(&r->protected, token, __ATOMIC_SEQ_CST);
        } while (token != __atomic_load_n(&g_alias_pub, __ATOMIC_SEQ_CST));
        if (token) {
#ifdef S2A_TEST_ALIAS_RCU
            void rp_test_alias_snapshot_pinned(void);
            rp_test_alias_snapshot_pinned();
#endif
            const struct alias_snap *s = (const struct alias_snap *)token;
            struct alias_memo_ent entry = {.gen = gen, .pub = token};
            const uint64_t out = alias_resolve(s->a, s->n, addr, len, &entry);
            __atomic_store_n(&r->protected, 0, __ATOMIC_RELEASE);
            alias_memo_remember(addr, &entry);
            return out;
        }
    }
    pthread_mutex_lock(&g_bmu);
    struct alias_memo_ent entry = {
        .pub = __atomic_load_n(&g_alias_pub, __ATOMIC_RELAXED),
        .gen = __atomic_load_n(&g_alias_gen, __ATOMIC_RELAXED),
    };
    const uint64_t out = alias_resolve(aliases, alias_count, addr, len, &entry);
    pthread_mutex_unlock(&g_bmu);
    alias_memo_remember(addr, &entry);
    return out;
}
uint64_t rp_alias_test_resolve(uint64_t addr, uint64_t len) { return buf_address(addr, len); }   // 宿主用例：直接核换算结果与备忘命中
static void alias_stale(struct shadow *s, struct mirror *m, uint64_t at, uint64_t len) {
    if (!m->synced) return;
    ep_bump();
    const size_t ps = nvn_dirty_page_size();
    uint64_t p = (at - s->page0) / ps, q = (at + len - 1 - s->page0) / ps;
    if (p >= s->npages) return;
    if (q >= s->npages) q = s->npages - 1;
    if (m->path == MP_LOG) stale_set(m, p, q);
    memset(m->synced + p, 0, (q - p + 1) * sizeof *m->synced);
}
static void alias_dirty(const struct buf_alias *a, uint64_t lo, uint64_t hi) {
    struct shadow *s = nvn_hm_get(&g_shadow, &a->pool);
    if (!s || s->failed) return;
    for (int i = 0; i < 2; i++) alias_stale(s, &s->m[i], a->phys + (lo - a->lo), hi - lo);
}
int rp_buf_alias_set(uint64_t at, uint64_t len, uint64_t phys) {
    const uint8_t *pool = NULL;
    if (!len || len > UINT64_MAX - at || len > UINT64_MAX - phys) return 0;
    if (phys && !rp_pool_find(phys, len, &pool, NULL)) return 0;
    pthread_mutex_lock(&g_bmu); ep_bump();
    const uint64_t end = at + len;
    size_t first = alias_lower_bound(at), last = first;
    struct buf_alias put[3];
    size_t n = 0;
    if (first < alias_count && aliases[first].lo < at) {
        put[n] = aliases[first]; put[n++].hi = at;
    }
    if (phys) put[n++] = (struct buf_alias){at, end, phys, (uintptr_t)pool};
    while (last < alias_count && aliases[last].lo < end) last++;
    if (last > first && aliases[last - 1].hi > end) {
        put[n] = aliases[last - 1]; put[n].phys += end - put[n].lo; put[n++].lo = end;
    }
    size_t count = alias_count - (last - first) + n;
    if (count > alias_cap) {
        size_t cap = count * 2;
        struct buf_alias *p = realloc(aliases, cap * sizeof *p);
        if (!p) { pthread_mutex_unlock(&g_bmu); return 0; }
        aliases = p; alias_cap = cap;
    }
    for (size_t i = first; i < last; i++)
        alias_dirty(&aliases[i], at > aliases[i].lo ? at : aliases[i].lo,
                    end < aliases[i].hi ? end : aliases[i].hi);
    if (last < alias_count)
        memmove(aliases + first + n, aliases + last, (alias_count - last) * sizeof *aliases);
    if (n) memcpy(aliases + first, put, n * sizeof *put);
    alias_count = count;
    size_t i = first ? first - 1 : first;
    while (i + 1 < alias_count && aliases[i].lo <= end) {
        struct buf_alias *a = &aliases[i], *b = a + 1;
        if (a->hi == b->lo && a->pool == b->pool && a->phys + (a->hi - a->lo) == b->phys) {
            a->hi = b->hi;
            memmove(b, b + 1, (--alias_count - i - 1) * sizeof *b);
        } else i++;
    }
    if (phys) {
        struct buf_alias a = {at, end, phys, (uintptr_t)pool};
        alias_dirty(&a, at, end);
    }
    alias_pub();
    pthread_mutex_unlock(&g_bmu);
    return 1;
}
