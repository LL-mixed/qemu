/* Explicit normal metadata W control; caller holds BQL, including reentrant IO. */
#include "hw/ub/uflow_managed_write_core.h"
#define UFLOW_MW_PROPERTY "uflow-managed-write-control-v1"
#define UFLOW_MW_FEATURE "uflow-managed-write-v1"
typedef struct UFlowMwState {
    bool enabled, alias_published;
    UFlowManagedWrite write;
    GsvaRouteAccess native;
    UFlowMcCommand accepted;
    BusControllerDev *ubc;
    char *reply;
} UFlowMwState;

static UFlowMwState *uflow_mw_state(BusControllerDev *ubc, bool create)
{
    if (!ubc) {
        return NULL;
    }
    if (!ubc->uflow_mw && create) {
        ubc->uflow_mw = g_new0(UFlowMwState, 1);
        ubc->uflow_mw->ubc = ubc;
    }
    return ubc->uflow_mw;
}

static bool uflow_mw_active(BusControllerDev *ubc)
{
    UFlowMwState *s = uflow_mw_state(ubc, false);
    return s && s->enabled && s->write.reads.active;
}

static bool uflow_mw_native_valid(void *opaque)
{
    UFlowMwState *s = opaque;
    GsvaRouteAccess actual;
    return s && (s->native.access_flags & 3) == 3 &&
           gsva_route_resolve_pto(&g_gsva_routes, s->native.local_pa, 1,
                                  s->ubc->parent.cna, &actual) == GSVA_OK &&
           gsva_route_access_equal(&actual, &s->native);
}

static int uflow_mw_transfer(UFlowMwState *s, uint64_t offset, uint8_t *bytes,
                             uint32_t length, bool write)
{
    const GsvaRouteAccess *n = &s->native;
    GsvaHomeIdentity identity = {.key = n->key,
                                 .home_cna = n->home_cna,
                                 .token_id = n->token_id,
                                 .token_value = n->token_value,
                                 .backing_token_id = n->backing_token_id};
    return ubc_sim_dec_remote_io(s->ubc, n->key.home_va + offset, n->backing_token_id,
                                 n->home_cna, bytes, length, true, write,
                                 &identity) == MEMTX_OK
               ? 0
               : -1;
}

static int uflow_mw_store(void *opaque, uint64_t offset, const uint8_t *bytes,
                          uint32_t length)
{
    return uflow_mw_transfer(opaque, offset, (uint8_t *)bytes, length, true);
}

static int uflow_mw_fetch(void *opaque, uint64_t offset, uint8_t *bytes,
                          uint32_t length)
{
    return uflow_mw_transfer(opaque, offset, bytes, length, false);
}

static bool uflow_mw_callback_matches(UFlowMwState *s, GsvaRouteEntry *route)
{
    GsvaRouteAccess actual;
    return gsva_route_resolve_pto(&g_gsva_routes, route->local_pa, 1,
                                  s->ubc->parent.cna, &actual) == GSVA_OK &&
           gsva_route_access_equal(&actual, &s->native);
}

static bool uflow_mw_cpu_read(GsvaRouteEntry *route, uint64_t offset, uint8_t *bytes,
                              uint32_t length, MemTxResult *result)
{
    BusControllerDev *ubc =
        g_sim_decoder && g_sim_decoder->bcs ? g_sim_decoder->bcs->ubc_dev : NULL;
    UFlowMwState *s = ubc ? uflow_mw_state(ubc, false) : NULL;
    int rc;
    if (!s || !s->enabled || !s->write.reads.active ||
        route->key.home_va != s->native.key.home_va) {
        return false;
    }
    if (!uflow_mw_callback_matches(s, route)) {
        uflow_mw_fail(&s->write);
        *result = MEMTX_ACCESS_ERROR;
        return true;
    }
    rc = uflow_mw_read(&s->write, offset, bytes, length, uflow_mw_store,
                       uflow_mw_fetch, uflow_mw_native_valid, s);
    if (rc == UFLOW_MC_MISS) {
        uflow_mw_fail(&s->write);
    }
    *result = rc == UFLOW_MC_OK ? MEMTX_OK : MEMTX_ACCESS_ERROR;
    return true;
}

static bool uflow_mw_cpu_write(GsvaRouteEntry *route, uint64_t offset,
                               const uint8_t *bytes, uint32_t length,
                               MemTxResult *result)
{
    BusControllerDev *ubc =
        g_sim_decoder && g_sim_decoder->bcs ? g_sim_decoder->bcs->ubc_dev : NULL;
    UFlowMwState *s = ubc ? uflow_mw_state(ubc, false) : NULL;
    int rc;
    if (!s || !s->enabled || !s->write.reads.active ||
        route->key.home_va != s->native.key.home_va) {
        return false;
    }
    if (!uflow_mw_callback_matches(s, route)) {
        uflow_mw_fail(&s->write);
        *result = MEMTX_ACCESS_ERROR;
        return true;
    }
    rc = uflow_mw_write(&s->write, offset, bytes, length, uflow_mw_store,
                        uflow_mw_native_valid, s);
    if (rc == UFLOW_MC_MISS) {
        uflow_mw_fail(&s->write);
    }
    *result = rc == UFLOW_MC_OK ? MEMTX_OK : MEMTX_ACCESS_ERROR;
    return true;
}

static bool uflow_mw_blocks_close(BusControllerDev *ubc, const GsvaKeyV1 *key)
{
    UFlowMwState *s = uflow_mw_state(ubc, false);
    return s && s->enabled && s->write.reads.active &&
           gsva_key_base_equal(&s->native.key, key);
}

static int uflow_mw_event(BusControllerDev *ubc, const GsvaKeyV1 *key, bool revoke)
{
    UFlowMwState *s = uflow_mw_state(ubc, false);
    if (s && s->write.reads.active && key &&
        !memcmp(&s->native.key, key, sizeof(*key))) {
        uflow_mw_invalidate(&s->write, revoke);
        if (s->write.failed) {
            return GSVA_ERR_COH_PENDING;
        }
    }
    return GSVA_OK;
}

static int uflow_mw_fence(BusControllerDev *ubc, const GsvaKeyV1 *key)
{
    UFlowMwState *s = ubc ? uflow_mw_state(ubc, false) : NULL;
    if (!s || !uflow_mw_blocks_close(ubc, key)) {
        return GSVA_OK;
    }
    if (memcmp(key, &s->native.key, sizeof(*key))) {
        return GSVA_ERR_COH_PENDING;
    }
    return uflow_mw_flush(&s->write, uflow_mw_store, uflow_mw_native_valid, s) ==
                   UFLOW_MC_OK
               ? GSVA_OK
               : GSVA_ERR_COH_PENDING;
}

static void uflow_mw_reply(UFlowMwState *s, const UFlowMcCommand *c, const char *code,
                           const GsvaRouteAccess *native)
{
    QDict *reply = uflow_grant_reply(&s->write.reads, c, code, native,
                                     UFLOW_MW_FEATURE,
                                     "UFlow-Catalog-exclusive-W-with-native-RW-verification");
    QDict *writes = qdict_new();

    qdict_put_bool(reply, "uncertain", s->write.failed);
    qdict_put_int(reply, "write_in_flight", s->write.pending);
    qdict_put_int(reply, "dirty_bytes", s->write.dirty);
    uflow_mc_put_u64(writes, "cpu_callbacks", s->write.writes);
    uflow_mc_put_u64(writes, "accepted_bytes", s->write.accepted_bytes);
    uflow_mc_put_u64(writes, "strict_flush_calls", s->write.flushes);
    uflow_mc_put_u64(writes, "completed_bytes", s->write.completed_bytes);
    uflow_mc_put_u64(writes, "failures", s->write.failures);
    qdict_put_obj(reply, "write_counters", QOBJECT(writes));
    uflow_store_reply(&s->reply, reply);
}

static bool uflow_mw_enabled_get(Object *obj, Error **errp)
{
    UFlowMwState *s = uflow_mw_state(BUS_CONTROLLER_DEV(obj), false);
    return s && s->enabled;
}

static void uflow_mw_enabled_set(Object *obj, bool value, Error **errp)
{
    if (DEVICE(obj)->realized) {
        error_setg(errp, "managed W is construction-only");
        return;
    }
    uflow_mw_state(BUS_CONTROLLER_DEV(obj), true)->enabled = value;
}

static char *uflow_mw_control_get(Object *obj, Error **errp)
{
    UFlowMwState *s = uflow_mw_state(BUS_CONTROLLER_DEV(obj), false);
    if (!s || !s->enabled || !s->reply) {
        error_setg(errp, "no enabled W metadata transaction");
        return NULL;
    }
    return g_strdup(s->reply);
}

static void uflow_mw_control_set(Object *obj, const char *wire, Error **errp)
{
    BusControllerDev *ubc = BUS_CONTROLLER_DEV(obj);
    UFlowMwState *s = uflow_mw_state(ubc, false);
    UFlowMcCommand c;
    GsvaRouteAccess native;
    static const char *codes[] = {"ok",     "denied", "busy",   "denied",
                                  "replay", "full",   "unknown"};
    int rc;
    if (!s || !s->enabled || !uflow_grant_decode(wire, &c, true)) {
        error_setg(errp, "disabled or malformed bounded W metadata control");
        return;
    }
    if (c.op == 3 || c.op == 5) {
        /* Operation byte alone may differ. Bind authority, correlation, opaque
         * descriptor and every native/range field to the exact accepted grant. */
        bool accepted = c.generation == s->accepted.generation &&
                        !memcmp(c.body + 8, s->accepted.body + 8, sizeof(c.body) - 8);
        bool was_active = s->write.reads.active;
        rc = !accepted   ? UFLOW_MC_DENIED
             : c.op == 3 ? uflow_mw_end(&s->write, c.generation, c.id, uflow_mw_store,
                                        uflow_mw_native_valid, s)
                         : uflow_mw_flush(&s->write, uflow_mw_store,
                                          uflow_mw_native_valid, s);
        uflow_mw_reply(s, &c, codes[rc], accepted ? &s->native : NULL);
        if (c.op == 3 && was_active && rc == UFLOW_MC_OK) {
            /* At most 512 accepted grant pairs; metadata only, no hot-loop log. */
            (qemu_log)("UFLOW_MW_END generation=%" PRIu64
                       " active=0 dirty=0 fills=0 pages=0\n",
                       c.generation);
        }
        return;
    }
    if (!uflow_mc_resolve(ubc, &c, &native) || (native.access_flags & 3) != 3) {
        uflow_mw_reply(s, &c, "denied", NULL);
        return;
    }
    if (c.op == 2) {
        UFlowMcState *r = uflow_mc_state(ubc, false);
        rc = r && r->cache.active
                 ? UFLOW_MC_BUSY
                 : uflow_mw_begin(&s->write, c.generation, c.id, c.correlation,
                                  c.q[MC_OFFSET], c.q[MC_LENGTH]);
        if (rc == UFLOW_MC_OK) {
            s->native = native;
            s->accepted = c;
            (qemu_log)("UFLOW_MW_BEGIN generation=%" PRIu64 " offset=%" PRIu64
                       " length=%" PRIu64 " active=1 dirty=0\n",
                       c.generation, c.q[MC_OFFSET], c.q[MC_LENGTH]);
        }
        uflow_mw_reply(s, &c, codes[rc], &native);
    } else {
        uflow_mw_reply(s, &c, s->write.failed ? "unknown" : "ok", &native);
    }
}

static bool uflow_mw_publish_alias(BusControllerDev *ubc, Error **errp)
{
    if (!uflow_mw_enabled_get(OBJECT(ubc), NULL)) {
        return true;
    }
    if (object_property_find(OBJECT(qdev_get_machine()), UFLOW_MW_PROPERTY)) {
        error_setg(errp, "managed W requires one UBC per Guest");
        return false;
    }
    object_property_add_alias(OBJECT(qdev_get_machine()), UFLOW_MW_PROPERTY,
                              OBJECT(ubc), UFLOW_MW_PROPERTY);
    uflow_mw_state(ubc, false)->alias_published = true;
    qatomic_inc(&uflow_log_users);
    return true;
}

static void uflow_mw_finalize(BusControllerDev *ubc)
{
    UFlowMwState *s = uflow_mw_state(ubc, false);
    if (!s) {
        return;
    }
    assert(!s->write.pending && !s->write.reads.in_flight);
    if (s->alias_published) {
        qatomic_dec(&uflow_log_users);
    }
    if (s->alias_published &&
        object_property_find(OBJECT(qdev_get_machine()), UFLOW_MW_PROPERTY)) {
        object_property_del(OBJECT(qdev_get_machine()), UFLOW_MW_PROPERTY);
    }
    uflow_mc_destroy(&s->write.reads);
    g_free(s->reply);
    ubc->uflow_mw = NULL;
    g_free(s);
}
