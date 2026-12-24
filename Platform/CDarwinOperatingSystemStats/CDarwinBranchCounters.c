//
// Copyright (c) 2022 Ordo One AB.
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
//
// You may obtain a copy of the License at
// http://www.apache.org/licenses/LICENSE-2.0
//

#include "CDarwinOperatingSystemStats.h"

#if TARGET_OS_OSX

#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdlib.h>

#define KPC_MAX_COUNTERS 32
#define KPC_CLASS_CONFIGURABLE_MASK (1u << 1)
#define KPEP_USER_COUNTING 1u

#define LOAD_SYMBOL(library, target, symbol) \
    do { \
        target = (__typeof__(target))dlsym(library, #symbol); \
        if (!target) { \
            goto cleanup; \
        } \
    } while (0)

typedef struct kpep_db kpep_db;
typedef struct kpep_config kpep_config;
typedef struct kpep_event kpep_event;

/// @brief Branch counter indices and saved PMU configuration.
struct CDarwinBranchCounters {
    void *kperf;
    uint32_t classes;
    uint32_t previousCounting;
    uint64_t previousConfig[KPC_MAX_COUNTERS];
    size_t branchIndex;
    size_t branchMissIndex;
    bool claimed;
    bool restoreConfig;
    bool restoreCounting;
    bool restoreThreadCounting;
    int (*forceAllCounters)(int);
    int (*setConfig)(uint32_t, uint64_t *);
    int (*setCounting)(uint32_t);
    int (*setThreadCounting)(uint32_t);
    int (*getThreadCounters)(uint32_t, uint32_t, uint64_t *);
};

static atomic_flag branchCountersInUse = ATOMIC_FLAG_INIT;

/// @brief Maps kperf failures to errno codes.
/// @param status kperf return value. Negative values use errno or fall back to EIO.
/// @return 0 on success, ENOTSUP for unsupported PMU counters, or another error code.
static int kpcResult(int status) {
    if (status < 0) {
        status = errno ? errno : EIO;
    }
    if (status == ENOENT || status == ENODEV || status == ENOSYS || status == EOPNOTSUPP) {
        return ENOTSUP;
    }
    return status;
}

/// @brief Builds the PMU configuration for user-space branches and branch misses.
/// @param counters Receives the counter class mask and event indices.
/// @param registers Buffer for KPC_MAX_COUNTERS configuration registers.
/// @param registerCount Receives the number of configuration registers.
/// @return 0 on success, or ENOTSUP on failure.
static int configureBranchEvents(struct CDarwinBranchCounters *counters, uint64_t *registers, size_t *registerCount) {
    void *kperfdata = dlopen("/System/Library/PrivateFrameworks/kperfdata.framework/kperfdata", RTLD_NOW | RTLD_LOCAL);
    if (!kperfdata) {
        return ENOTSUP;
    }

    kpep_db *database = NULL;
    kpep_config *config = NULL;
    int error = ENOTSUP;
    int (*createDatabase)(const char *, kpep_db **);
    void (*freeDatabase)(kpep_db *);
    int (*getEvent)(kpep_db *, const char *, kpep_event **);
    int (*createConfig)(kpep_db *, kpep_config **);
    void (*freeConfig)(kpep_config *);
    int (*forceCounters)(kpep_config *);
    int (*addEvent)(kpep_config *, kpep_event **, uint32_t, uint32_t *);
    int (*getClasses)(kpep_config *, uint32_t *);
    int (*getRegisterCount)(kpep_config *, size_t *);
    int (*getRegisters)(kpep_config *, uint64_t *, size_t);
    int (*getCounterMap)(kpep_config *, size_t *, size_t);

    LOAD_SYMBOL(kperfdata, createDatabase, kpep_db_create);
    LOAD_SYMBOL(kperfdata, freeDatabase, kpep_db_free);
    LOAD_SYMBOL(kperfdata, getEvent, kpep_db_event);
    LOAD_SYMBOL(kperfdata, createConfig, kpep_config_create);
    LOAD_SYMBOL(kperfdata, freeConfig, kpep_config_free);
    LOAD_SYMBOL(kperfdata, forceCounters, kpep_config_force_counters);
    LOAD_SYMBOL(kperfdata, addEvent, kpep_config_add_event);
    LOAD_SYMBOL(kperfdata, getClasses, kpep_config_kpc_classes);
    LOAD_SYMBOL(kperfdata, getRegisterCount, kpep_config_kpc_count);
    LOAD_SYMBOL(kperfdata, getRegisters, kpep_config_kpc);
    LOAD_SYMBOL(kperfdata, getCounterMap, kpep_config_kpc_map);

    if (createDatabase(NULL, &database) != 0 || !database
        || createConfig(database, &config) != 0 || !config
        || forceCounters(config) != 0) {
        goto cleanup;
    }

#if defined(__x86_64__)
    const char *eventNames[] = { "BR_INST_RETIRED.ALL_BRANCHES", "BR_MISP_RETIRED.ALL_BRANCHES" };
#else
    const char *eventNames[] = { "INST_BRANCH", "BRANCH_MISPRED_NONSPEC" };
#endif
    size_t counterMap[] = { SIZE_MAX, SIZE_MAX };
    for (size_t i = 0; i < sizeof(eventNames) / sizeof(eventNames[0]); i++) {
        kpep_event *event = NULL;
        if (getEvent(database, eventNames[i], &event) != 0 || !event
            || addEvent(config, &event, KPEP_USER_COUNTING, NULL) != 0) {
            goto cleanup;
        }
    }

    if (getClasses(config, &counters->classes) != 0 || !(counters->classes & KPC_CLASS_CONFIGURABLE_MASK)
        || getRegisterCount(config, registerCount) != 0 || !*registerCount || *registerCount > KPC_MAX_COUNTERS
        || getRegisters(config, registers, KPC_MAX_COUNTERS * sizeof(*registers)) != 0
        || getCounterMap(config, counterMap, sizeof(counterMap)) != 0
        || counterMap[0] >= KPC_MAX_COUNTERS || counterMap[1] >= KPC_MAX_COUNTERS || counterMap[0] == counterMap[1]) {
        goto cleanup;
    }

    counters->branchIndex = counterMap[0];
    counters->branchMissIndex = counterMap[1];
    error = 0;

cleanup:
    if (config) {
        freeConfig(config);
    }
    if (database) {
        freeDatabase(database);
    }
    dlclose(kperfdata);
    return error;
}

/// @brief Enables per-thread PMU counters for branches and branch misses.
/// @param result Receives the state to pass to CDarwinBranchCountersDisable, or NULL on failure.
/// @return 0 on success, or an error code.
int CDarwinBranchCountersEnable(struct CDarwinBranchCounters **result) {
    if (!result) {
        return EINVAL;
    }
    *result = NULL;
    if (atomic_flag_test_and_set_explicit(&branchCountersInUse, memory_order_acquire)) {
        return EBUSY;
    }

    struct CDarwinBranchCounters *counters = calloc(1, sizeof(*counters));
    if (!counters) {
        atomic_flag_clear_explicit(&branchCountersInUse, memory_order_release);
        return ENOMEM;
    }

    int error = ENOTSUP;
    counters->kperf = dlopen("/System/Library/PrivateFrameworks/kperf.framework/kperf", RTLD_NOW | RTLD_LOCAL);
    if (!counters->kperf) {
        goto cleanup;
    }

    int (*getForced)(int *);
    int (*getConfig)(uint32_t, uint64_t *);
    uint32_t (*getConfigCount)(uint32_t);
    uint32_t (*getCounterCount)(uint32_t);
    uint32_t (*getCounting)(void);
    uint32_t (*getThreadCounting)(void);
    LOAD_SYMBOL(counters->kperf, getForced, kpc_force_all_ctrs_get);
    LOAD_SYMBOL(counters->kperf, getConfig, kpc_get_config);
    LOAD_SYMBOL(counters->kperf, getConfigCount, kpc_get_config_count);
    LOAD_SYMBOL(counters->kperf, getCounterCount, kpc_get_counter_count);
    LOAD_SYMBOL(counters->kperf, getCounting, kpc_get_counting);
    LOAD_SYMBOL(counters->kperf, getThreadCounting, kpc_get_thread_counting);
    LOAD_SYMBOL(counters->kperf, counters->forceAllCounters, kpc_force_all_ctrs_set);
    LOAD_SYMBOL(counters->kperf, counters->setConfig, kpc_set_config);
    LOAD_SYMBOL(counters->kperf, counters->setCounting, kpc_set_counting);
    LOAD_SYMBOL(counters->kperf, counters->setThreadCounting, kpc_set_thread_counting);
    LOAD_SYMBOL(counters->kperf, counters->getThreadCounters, kpc_get_thread_counters);

    int forced = 0;
    errno = 0;
    error = kpcResult(getForced(&forced));
    if (error) {
        goto cleanup;
    }
    if (forced) {
        error = EBUSY;
        goto cleanup;
    }

    uint64_t registers[KPC_MAX_COUNTERS] = {0};
    size_t registerCount = 0;
    error = configureBranchEvents(counters, registers, &registerCount);
    if (error) {
        goto cleanup;
    }

    errno = 0;
    counters->previousCounting = getCounting();
    if (errno || counters->previousCounting == UINT32_MAX) {
        error = kpcResult(-1);
        goto cleanup;
    }
    uint32_t threadCounting = getThreadCounting();
    if (errno || threadCounting == UINT32_MAX) {
        error = kpcResult(-1);
        goto cleanup;
    }
    if (threadCounting || (counters->previousCounting & counters->classes)) {
        error = EBUSY;
        goto cleanup;
    }

    error = kpcResult(counters->forceAllCounters(1));
    if (error) {
        if (error == EACCES && getForced(&forced) == 0 && forced) {
            error = EBUSY;
        }
        goto cleanup;
    }
    counters->claimed = true;

    errno = 0;
    uint32_t counterCount = getCounterCount(counters->classes);
    if (counterCount > KPC_MAX_COUNTERS || counters->branchIndex >= counterCount || counters->branchMissIndex >= counterCount
        || getConfigCount(counters->classes) != registerCount) {
        error = errno ? kpcResult(-1) : ENOTSUP;
        goto cleanup;
    }

    errno = 0;
    error = kpcResult(getConfig(counters->classes, counters->previousConfig));
    if (error) {
        goto cleanup;
    }
    counters->restoreConfig = true;
    errno = 0;
    error = kpcResult(counters->setConfig(counters->classes, registers));
    if (error) {
        goto cleanup;
    }
    counters->restoreCounting = true;
    errno = 0;
    error = kpcResult(counters->setCounting(counters->classes));
    if (error) {
        goto cleanup;
    }
    counters->restoreThreadCounting = true;
    errno = 0;
    error = kpcResult(counters->setThreadCounting(counters->classes));
    if (error) {
        goto cleanup;
    }

    *result = counters;
    return 0;

cleanup:
    CDarwinBranchCountersDisable(counters);
    return error;
}

/// @brief Reads the calling thread's PMU counters.
/// @param counters State returned by CDarwinBranchCountersEnable.
/// @param values Receives the counts and thread ID on success. Unchanged on failure.
/// @return 0 on success, or an error code.
int CDarwinBranchCountersCurrent(struct CDarwinBranchCounters *counters, struct branchCounters *values) {
    if (!counters || !values) {
        return EINVAL;
    }

    uint64_t threadID;
    int error = pthread_threadid_np(NULL, &threadID);
    if (error) {
        return error;
    }
    uint64_t sample[KPC_MAX_COUNTERS];
    sample[counters->branchIndex] = UINT64_MAX;
    sample[counters->branchMissIndex] = UINT64_MAX;
    errno = 0;
    error = kpcResult(counters->getThreadCounters(0, KPC_MAX_COUNTERS, sample));
    if (error) {
        return error;
    }
    if (sample[counters->branchIndex] == UINT64_MAX || sample[counters->branchMissIndex] == UINT64_MAX) {
        return EIO;
    }

    *values = (struct branchCounters){
        .branches = sample[counters->branchIndex],
        .branchMisses = sample[counters->branchMissIndex],
        .threadID = threadID,
    };
    return 0;
}

/// @brief Attempts to restore the previous PMU configuration and releases the counters.
/// @param counters State to free, or NULL.
void CDarwinBranchCountersDisable(struct CDarwinBranchCounters *counters) {
    if (!counters) {
        return;
    }

    if (counters->restoreThreadCounting) {
        counters->setThreadCounting(0);
    }
    if (counters->restoreConfig) {
        counters->setConfig(counters->classes, counters->previousConfig);
    }
    if (counters->restoreCounting) {
        counters->setCounting(counters->previousCounting);
    }
    if (counters->claimed) {
        counters->forceAllCounters(0);
    }
    if (counters->kperf) {
        dlclose(counters->kperf);
    }
    free(counters);
    atomic_flag_clear_explicit(&branchCountersInUse, memory_order_release);
}

#endif

