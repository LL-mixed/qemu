/* Normal opt-in simulator metadata API; all calls require the BQL. */
#ifndef UFLOW_MANAGED_CACHE_CONTROL_H
#define UFLOW_MANAGED_CACHE_CONTROL_H
#include "hw/ub/ub_ubc.h"
/* An uncertain write must not produce a successful coherence receipt. */
int ubc_uflow_managed_invalidate(BusControllerDev *ubc,
                                const GsvaKeyV1 *key, bool revoke);
bool ubc_uflow_managed_blocks_close(BusControllerDev *ubc,
                                    const GsvaKeyV1 *key);
#endif
