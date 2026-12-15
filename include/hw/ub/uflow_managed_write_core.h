/* BQL-serialized write grant buffer. No data is supplied by host control.
 * CPU stores supply every dirty byte. Only real strict native completion clears
 * it. Invalidation during an unlocked/reentrant flush is sticky uncertainty.
 */
#ifndef UFLOW_MANAGED_WRITE_CORE_H
#define UFLOW_MANAGED_WRITE_CORE_H
#include "hw/ub/uflow_managed_cache_core.h"

#define UFLOW_MW_UNKNOWN 6
typedef int (*UFlowMwStore)(void *, uint64_t, const uint8_t *, uint32_t);
typedef struct UFlowManagedWrite {
    UFlowManagedCache reads;
    bool failed, staged;
    uint32_t pending, dirty, span;
    uint64_t start, writes, accepted_bytes, flushes, completed_bytes, failures;
    uint8_t data[UFLOW_MC_PAGE], mask[UFLOW_MC_PAGE / 8];
} UFlowManagedWrite;

static inline bool uflow_mw_bit(const UFlowManagedWrite *m, uint32_t at)
{
    return (m->mask[at / 8] >> (at % 8)) & 1;
}

static inline int uflow_mw_fail(UFlowManagedWrite *m)
{
    m->failed = true;
    m->reads.revoking = true;
    uflow_mc_count(&m->reads, &m->failures, 1);
    uflow_mc_invalidate(&m->reads);
    return UFLOW_MW_UNKNOWN;
}

static inline int uflow_mw_begin(UFlowManagedWrite *m, uint64_t generation,
    const uint8_t id[32], const uint8_t operation[32], uint64_t offset,
    uint64_t length)
{
    int rc;
    if (!m) { return UFLOW_MC_DENIED; }
    if (m->failed) { return UFLOW_MW_UNKNOWN; }
    if (m->pending || m->dirty) { return UFLOW_MC_BUSY; }
    rc = uflow_mc_begin(&m->reads, generation, id, operation, offset, length);
    if (rc != UFLOW_MC_OK) { return rc; }
    m->staged = false;
    m->writes = m->accepted_bytes = m->flushes = m->completed_bytes = 0;
    m->failures = 0;
    memset(m->mask, 0, sizeof(m->mask));
    return UFLOW_MC_OK;
}

static inline void uflow_mw_invalidate(UFlowManagedWrite *m, bool revoke)
{
    if (!m || !m->reads.active) { return; }
    if (revoke || m->dirty || m->pending || m->reads.in_flight) {
        uflow_mw_fail(m);
    } else {
        uflow_mc_invalidate(&m->reads);
    }
}

static inline int uflow_mw_flush(UFlowManagedWrite *m, UFlowMwStore store,
    UFlowMcNativeValid valid, void *opaque)
{
    if (!m || !m->reads.active || !store || !valid) { return UFLOW_MC_DENIED; }
    if (m->failed) { return UFLOW_MW_UNKNOWN; }
    if (m->pending || m->reads.in_flight) { return UFLOW_MC_BUSY; }
    if (!valid(opaque)) { return uflow_mw_fail(m); }
    for (uint32_t at = 0; at < m->span && m->dirty;) {
        uint32_t first, length;
        uint64_t epoch;
        int rc;
        if (!uflow_mw_bit(m, at)) { at++; continue; }
        first = at;
        while (at < m->span && uflow_mw_bit(m, at)) { at++; }
        length = at - first;
        epoch = m->reads.epoch;
        m->pending++;
        m->reads.in_flight++;
        uflow_mc_count(&m->reads, &m->flushes, 1);
        rc = store(opaque, m->start + first, m->data + first, length);
        m->pending--;
        m->reads.in_flight--;
        if (rc == 0) {
            uflow_mc_count(&m->reads, &m->completed_bytes, length);
        }
        if (rc != 0 || m->failed || !m->reads.active ||
            m->reads.epoch != epoch || !valid(opaque)) {
            return uflow_mw_fail(m);
        }
        for (uint32_t i = first; i < at; i++) {
            m->mask[i / 8] &= (uint8_t)~(1u << (i % 8));
        }
        m->dirty -= length;
        uflow_mc_invalidate(&m->reads);
    }
    return UFLOW_MC_OK;
}

static inline int uflow_mw_write(UFlowManagedWrite *m, uint64_t offset,
    const uint8_t *bytes, uint32_t length, UFlowMwStore store,
    UFlowMcNativeValid valid, void *opaque)
{
    uint32_t done = 0;
    if (!m || !m->reads.active || !length || offset < m->reads.offset ||
        offset - m->reads.offset > m->reads.length ||
        length > m->reads.length - (offset - m->reads.offset)) {
        return UFLOW_MC_MISS;
    }
    if (m->failed) { return UFLOW_MW_UNKNOWN; }
    if (m->pending || m->reads.in_flight || !bytes || !valid ||
        !valid(opaque)) { return uflow_mw_fail(m); }
    uflow_mc_count(&m->reads, &m->writes, 1);
    while (done < length) {
        uint64_t at = offset + done;
        uint64_t base = at - at % UFLOW_MC_PAGE;
        uint64_t start = base > m->reads.offset ? base : m->reads.offset;
        uint64_t end = m->reads.offset + m->reads.length;
        uint32_t count, inside;
        int rc;
        if (UINT64_MAX - base >= UFLOW_MC_PAGE && end > base + UFLOW_MC_PAGE) {
            end = base + UFLOW_MC_PAGE;
        }
        if (!m->staged || m->start != start) {
            rc = uflow_mw_flush(m, store, valid, opaque);
            if (rc != UFLOW_MC_OK) { return rc; }
            m->start = start;
            m->span = end - start;
            m->staged = true;
            memset(m->mask, 0, sizeof(m->mask));
        }
        if (!m->dirty) { uflow_mc_invalidate(&m->reads); }
        inside = at - start;
        count = end - at < length - done ? end - at : length - done;
        for (uint32_t i = 0; i < count; i++) {
            uint32_t index = inside + i;
            if (!uflow_mw_bit(m, index)) {
                m->mask[index / 8] |= 1u << (index % 8);
                m->dirty++;
            }
            m->data[index] = bytes[done + i];
        }
        uflow_mc_count(&m->reads, &m->accepted_bytes, count);
        done += count;
        if (m->dirty == m->span) {
            rc = uflow_mw_flush(m, store, valid, opaque);
            if (rc != UFLOW_MC_OK) { return rc; }
        }
    }
    return UFLOW_MC_OK;
}

static inline int uflow_mw_read(UFlowManagedWrite *m, uint64_t offset,
    uint8_t *bytes, uint32_t length, UFlowMwStore store, UFlowMcFetch fetch,
    UFlowMcNativeValid valid, void *opaque)
{
    int rc;
    if (!m || !m->reads.active || !length || offset < m->reads.offset ||
        offset - m->reads.offset > m->reads.length ||
        length > m->reads.length - (offset - m->reads.offset)) {
        return UFLOW_MC_MISS;
    }
    rc = uflow_mw_flush(m, store, valid, opaque);
    if (rc != UFLOW_MC_OK) { return rc; }
    rc = uflow_mc_read(&m->reads, offset, bytes, length, fetch, valid, opaque);
    return rc == UFLOW_MC_OK ? rc : uflow_mw_fail(m);
}

static inline int uflow_mw_end(UFlowManagedWrite *m, uint64_t generation,
    const uint8_t id[32], UFlowMwStore store, UFlowMcNativeValid valid,
    void *opaque)
{
    int rc;
    if (!m || !id || m->failed) { return m && m->failed ? UFLOW_MW_UNKNOWN : UFLOW_MC_DENIED; }
    if (!m->reads.active) { return uflow_mc_end(&m->reads, generation, id); }
    if (m->reads.generation != generation || memcmp(m->reads.id, id, 32)) {
        return UFLOW_MC_DENIED;
    }
    rc = uflow_mw_flush(m, store, valid, opaque);
    if (rc != UFLOW_MC_OK) { return rc; }
    return uflow_mc_end(&m->reads, generation, id);
}
#endif
