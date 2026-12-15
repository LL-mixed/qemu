/* Per-source-site bounded diagnostics; mandatory publication events preserved. */
#ifndef UFLOW_BOUNDED_LOG_H
#define UFLOW_BOUNDED_LOG_H
#include "qemu/atomic.h"
#include "qemu/log.h"
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
/* Preserve ordinary QEMU logs until a managed endpoint is published. */
extern unsigned int uflow_log_users;
typedef struct UFlowLogBucket { _Atomic uint64_t count; } UFlowLogBucket;
static inline __attribute__((format(printf, 4, 5)))
void uflow_bounded_log(UFlowLogBucket *bucket, const char *file,
                                      int line, const char *fmt, ...)
{
    uint64_t previous = atomic_load_explicit(&bucket->count, memory_order_relaxed);
    uint64_t count;
    bool mandatory = !strncmp(fmt, "SIM_DEC: OBMM bootstrap publish ",
                              sizeof("SIM_DEC: OBMM bootstrap publish ") - 1) ||
                     !strncmp(fmt, "SIM_DEC: OBMM export retired ",
                              sizeof("SIM_DEC: OBMM export retired ") - 1) ||
                     !strncmp(fmt, "UFLOW_MC_BEGIN ", sizeof("UFLOW_MC_BEGIN ") - 1) ||
                     !strncmp(fmt, "UFLOW_MC_END ", sizeof("UFLOW_MC_END ") - 1);
    while (previous != UINT64_MAX &&
           !atomic_compare_exchange_weak_explicit(&bucket->count, &previous,
             previous + 1, memory_order_relaxed, memory_order_relaxed)) { }
    count = previous == UINT64_MAX ? previous : previous + 1;
    if (mandatory || count <= 8) {
        char text[768];
        va_list ap;
        int length;
        va_start(ap, fmt);
        length = vsnprintf(text, sizeof(text), fmt, ap);
        va_end(ap);
        if (length >= 0) {
            qemu_log("%s%s", text, (size_t)length >= sizeof(text) ?
                     " [UFLOW_LOG_TRUNCATED]\n" : "");
        }
    } else if ((count & (count - 1)) == 0) {
        const char *name = strrchr(file, '/');
        qemu_log("UFLOW_LOG_SUPPRESSED site=%s:%d occurrences=%" PRIu64
                 " exact_text_retained=8 suppressed=%" PRIu64 "\n",
                 name ? name + 1 : file, line, count, count - 8);
    }
}
#define UFLOW_BOUNDED_LOG(...) do { \
    static UFlowLogBucket uflow_site_bucket; \
    if (qatomic_read(&uflow_log_users)) { \
        uflow_bounded_log(&uflow_site_bucket, __FILE__, __LINE__, __VA_ARGS__); \
    } else { \
        (qemu_log)(__VA_ARGS__); \
    } \
} while (0)
#endif
