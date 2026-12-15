/* Test real grant state transitions with synchronous/re-entrant I/O. */
#include "qemu/osdep.h"
#include "hw/ub/uflow_managed_write_core.h"

static const uint8_t grant[32] = { 1 };
static const uint8_t other[32] = { 2 };
static const uint8_t operation[32] = { 3 };

typedef struct Fixture {
    UFlowManagedWrite w;
    uint8_t home[2 * UFLOW_MC_PAGE];
    bool invalid, end_during_fetch, invalidate_during_store, fail_store;
    unsigned fetches, stores;
} Fixture;

static bool valid(void *opaque)
{
    Fixture *f = opaque;
    return !f->invalid;
}

static int fetch(void *opaque, uint64_t offset, uint8_t *bytes, uint32_t length)
{
    Fixture *f = opaque;
    UFlowManagedCache *m = &f->w.reads;

    g_assert_cmpuint(offset, >=, m->offset);
    g_assert_cmpuint(offset + length, <=, m->offset + m->length);
    g_assert_cmpuint(offset + length, <=, sizeof(f->home));
    f->fetches++;
    memcpy(bytes, f->home + offset, length);
    if (f->end_during_fetch) {
        g_assert_cmpint(uflow_mc_end(m, 1, grant), ==, UFLOW_MC_BUSY);
    }
    return 0;
}

static int store(void *opaque, uint64_t offset, const uint8_t *bytes,
                 uint32_t length)
{
    Fixture *f = opaque;

    g_assert_cmpuint(f->w.pending, ==, 1);
    g_assert_cmpuint(f->w.reads.in_flight, ==, 1);
    g_assert_cmpuint(offset + length, <=, sizeof(f->home));
    f->stores++;
    if (f->fail_store) {
        return -EIO;
    }
    memcpy(f->home + offset, bytes, length);
    if (f->invalidate_during_store) {
        uflow_mw_invalidate(&f->w, false);
    }
    return 0;
}

static void test_read_range(void)
{
    Fixture f = { 0 };
    UFlowManagedCache *m = &f.w.reads;
    const uint64_t off = UFLOW_MC_PAGE - 2;
    uint8_t data[4] = { 0 };

    g_assert_cmpint(uflow_mc_begin(m, 1, grant, operation, UINT64_MAX, 1),
                    ==, UFLOW_MC_DENIED);
    g_assert_cmpint(uflow_mc_begin(m, 1, grant, operation, off, 4), ==, UFLOW_MC_OK);
    g_assert_cmpint(uflow_mc_begin(m, 2, other, other, off, 4), ==, UFLOW_MC_BUSY);
    g_assert_true(uflow_mc_overlap(m, off - 1, 2));
    g_assert_false(uflow_mc_overlap(m, off + 4, 1));
    g_assert_cmpint(uflow_mc_read(m, off - 1, data, 4, fetch, valid, &f),
                    ==, UFLOW_MC_MISS);
    g_assert_cmpuint(f.fetches, ==, 0);
    memcpy(f.home + off, "abcd", 4);
    g_assert_cmpint(uflow_mc_read(m, off, data, 4, fetch, valid, &f), ==, UFLOW_MC_OK);
    g_assert_cmpmem(data, 4, "abcd", 4);
    g_assert_cmpuint(f.fetches, ==, 2);
    g_assert_cmpuint(m->counters.remote_bytes, ==, 4);
    f.invalid = true;
    g_assert_cmpint(uflow_mc_read(m, off, data, 4, fetch, valid, &f),
                    ==, UFLOW_MC_DENIED);
    f.invalid = false;
    g_assert_cmpint(uflow_mc_read(m, off, data, 4, fetch, valid, &f), ==, UFLOW_MC_OK);
    g_assert_cmpuint(m->counters.hits, ==, 2);
    uflow_mc_invalidate(m);
    f.end_during_fetch = true;
    g_assert_cmpint(uflow_mc_read(m, off, data, 4, fetch, valid, &f),
                    ==, UFLOW_MC_DENIED);
    g_assert_cmpuint(m->counters.late_discards, ==, 1);
    g_assert_cmpuint(m->pages, ==, 0);
    g_assert_cmpint(uflow_mc_end(m, 1, other), ==, UFLOW_MC_DENIED);
    g_assert_cmpint(uflow_mc_end(m, 1, grant), ==, UFLOW_MC_OK);
    g_assert_cmpint(uflow_mc_end(m, 1, grant), ==, UFLOW_MC_OK);
    g_assert_cmpint(uflow_mc_begin(m, 2, other, operation, off, 4),
                    ==, UFLOW_MC_REPLAY);
    uflow_mc_destroy(m);
}

static void test_write_range(void)
{
    Fixture f = { 0 };
    UFlowManagedWrite *w = &f.w;
    uint8_t buf[8] = { 0 };
    const uint8_t data[] = { 1, 2, 3, 4 };

    g_assert_cmpint(uflow_mw_begin(w, 1, grant, operation, 1, 5000), ==, UFLOW_MC_OK);
    g_assert_cmpint(uflow_mw_write(w, 0, data, 1, store, valid, &f), ==, UFLOW_MC_MISS);
    g_assert_cmpint(uflow_mw_write(w, 1, data, 1, store, valid, &f), ==, UFLOW_MC_OK);
    g_assert_cmpint(uflow_mw_write(w, 3, data, 2, store, valid, &f), ==, UFLOW_MC_OK);
    g_assert_cmpint(uflow_mw_write(w, 4, data + 2, 1, store, valid, &f), ==, UFLOW_MC_OK);
    g_assert_cmpuint(w->dirty, ==, 3);
    g_assert_cmpuint(f.stores, ==, 0);
    g_assert_cmpint(uflow_mw_read(w, 1, buf, 4, store, fetch, valid, &f), ==, UFLOW_MC_OK);
    g_assert_cmpmem(buf, 4, "\1\0\1\3", 4);
    g_assert_cmpuint(f.stores, ==, 2);
    g_assert_cmpint(uflow_mw_write(w, 4094, data, 4, store, valid, &f), ==, UFLOW_MC_OK);
    g_assert_cmpuint(w->dirty, ==, 2);
    g_assert_cmpint(uflow_mw_end(w, 1, other, store, valid, &f), ==, UFLOW_MC_DENIED);
    g_assert_cmpint(uflow_mw_end(w, 1, grant, store, valid, &f), ==, UFLOW_MC_OK);
    g_assert_cmpmem(f.home + 4094, 4, data, 4);
    g_assert_cmpuint(w->completed_bytes, ==, 7);
    g_assert_cmpuint(w->dirty, ==, 0);
    g_assert_false(w->reads.active);
    uflow_mc_destroy(&w->reads);
}

static void test_unknown_write(void)
{
    for (unsigned i = 0; i < 2; i++) {
        Fixture f = { .fail_store = i == 0, .invalidate_during_store = i == 1 };
        UFlowManagedWrite *w = &f.w;
        uint8_t data = 42;

        g_assert_cmpint(uflow_mw_begin(w, 1, grant, operation, 0, 8), ==, UFLOW_MC_OK);
        g_assert_cmpint(uflow_mw_write(w, 2, &data, 1, store, valid, &f), ==, UFLOW_MC_OK);
        g_assert_cmpint(uflow_mw_flush(w, store, valid, &f), ==, UFLOW_MW_UNKNOWN);
        g_assert_cmpint(uflow_mw_end(w, 1, grant, store, valid, &f), ==, UFLOW_MW_UNKNOWN);
        g_assert_cmpint(uflow_mw_begin(w, 2, other, other, 0, 8), ==, UFLOW_MW_UNKNOWN);
        g_assert_true(w->reads.active);
        g_assert_cmpuint(w->dirty, ==, 1);
        g_assert_cmpuint(f.stores, ==, 1);
        uflow_mc_destroy(&w->reads);
    }
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/uflow/read-range", test_read_range);
    g_test_add_func("/uflow/write-range", test_write_range);
    g_test_add_func("/uflow/unknown-write", test_unknown_write);
    return g_test_run();
}
