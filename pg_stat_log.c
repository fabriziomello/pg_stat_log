/*--------------------------------------------------------------------------
 *
 * pg_stat_log.c
 *		Cumulative statistics about log messages.
 *
 * Hooks into emit_log_hook to count log messages grouped by
 * (elevel, sqlerrcode, database_oid, user_oid, backend_type, query_id).
 * The query identifier is tracked only with pg_stat_log.compute_query_id.
 *
 * Connection lifecycle records written by log_connections and
 * log_disconnections are counted under extension-defined SQLSTATEs
 * (PSL01-PSL03), attributed to the connected database and login role.
 *
 * Uses the fixed-amount Custom Cumulative Stats API introduced in
 * PostgreSQL 18, following the same pattern as test_custom_fixed_stats.c.
 *
 * Copyright (c) 2026, PlanetScale Inc.
 *
 * IDENTIFICATION
 *		pg_stat_log/pg_stat_log.c
 *
 *--------------------------------------------------------------------------
 */

#include "postgres.h"

#include "funcapi.h"
#include "miscadmin.h"
#include "pgstat.h"
#include "access/xact.h"
#include "common/hashfn.h"
#include "nodes/queryjumble.h"
#include "storage/ipc.h"
#include "storage/proc.h"
#include "tcop/tcopprot.h"
#include "utils/builtins.h"
#include "utils/errcodes.h"
#include "utils/guc.h"
#include "utils/pgstat_internal.h"
#include "utils/timestamp.h"
#include "utils/tuplestore.h"

#include "pg_stat_log_errcodes.h"

#define PGSTAT_LOG_MODULE_NAME  "pg_stat_log"
#define PGSTAT_LOG_VERSION      "0.3" /* default_version in pg_stat_log.control */
#define PGSTAT_LOG_TRANCHE_NAME PGSTAT_LOG_MODULE_NAME

PG_MODULE_MAGIC_EXT(.name = PGSTAT_LOG_MODULE_NAME, .version = PGSTAT_LOG_VERSION);

/*
 * Custom stats kind ID — registered at
 * https://wiki.postgresql.org/wiki/CustomCumulativeStats
 */
#define PGSTAT_KIND_LOG 28

/* GUC defaults and bounds */
#define PGSTAT_LOG_MAX_DEFAULT 1024
#define PGSTAT_LOG_MIN_ENTRIES 64
#define PGSTAT_LOG_MAX_ENTRIES (PGSTAT_LOG_MAX_DEFAULT * PGSTAT_LOG_MAX_DEFAULT)

/*
 * Extension-defined SQLSTATEs for connection lifecycle records, which
 * PostgreSQL logs as 00000. Class "PS" is unused by core errcodes.txt.
 */
#define PGSTAT_LOG_ERRCODE_CONNECTION_AUTHENTICATED MAKE_SQLSTATE('P', 'S', 'L', '0', '1')
#define PGSTAT_LOG_ERRCODE_CONNECTION_AUTHORIZED    MAKE_SQLSTATE('P', 'S', 'L', '0', '2')
#define PGSTAT_LOG_ERRCODE_DISCONNECTION            MAKE_SQLSTATE('P', 'S', 'L', '0', '3')

/* Extension versions whose pg_stat_log_data() returns different columns */
typedef enum PgStatLogApiVersion
{
    PGSTAT_LOG_V0_1,
    PGSTAT_LOG_V0_3,
} PgStatLogApiVersion;

#define PGSTAT_LOG_DATA_COLS_V0_1 7
#define PGSTAT_LOG_DATA_COLS_V0_3 8
#define PGSTAT_LOG_DATA_COLS      8 /* maximum of above */

/*
 * Data structures
 */
typedef struct PgStatLogSlot
{
    int32          next; /* next slot index in bucket chain, or -1 */
    BackendType    backend_type;
    Oid            dboid;
    Oid            userid;
    int            elevel;
    int            sqlerrcode;
    int64          queryid; /* 0 if not tracked */
    PgStat_Counter count;
} PgStatLogSlot;

/*
 * Logical key for a stats slot. Passing one value keeps the hash, the slot
 * comparison, and the callers from repeating the same six fields; the slot
 * layout itself is persisted verbatim in the stats block and is unchanged.
 */
typedef struct PgStatLogKey
{
    BackendType backend_type;
    Oid         dboid;
    Oid         userid;
    int         elevel;
    int         sqlerrcode;
    int64       queryid;
} PgStatLogKey;

/*
 * Identifies the persisted PgStatLog layout.  Bump the version whenever the
 * block or its slot layout changes; max_entries only catches changes to the
 * block length.
 */
#define PGSTAT_LOG_LAYOUT_MAGIC   0x50534C47 /* "PSLG" */
#define PGSTAT_LOG_LAYOUT_VERSION 1

/*
 * Stats data block. Variable-length: a header followed by a payload laid out
 * as (entries first to keep 8-byte alignment without padding):
 *
 *   PgStatLogSlot entries[max_entries]   insertion-ordered slots
 *   int32         heads[max_entries]     bucket chain heads (-1 = empty)
 *
 * The slots form an index-based separate-chaining hash table: heads[bucket]
 * points to the first slot of a chain and each slot's "next" links the rest.
 * Slots are allocated sequentially (slot i is live iff i < num_entries) and
 * never evicted, so lookups, inserts, and drops walk only one bucket chain
 * (average length = load factor) and stay O(1) expected even at full load.
 * Links are array indices (not pointers), so the block is snapshot- and
 * persistence-safe.  Use the accessors below to reach each sub-array.
 *
 * Why not a standard PostgreSQL hash table?  The fixed-amount custom stats
 * API snapshots this block with a raw memcpy and persists/restores it
 * verbatim (fwrite/fread) with no serialize callbacks, so everything in the
 * block must be position-independent and self-contained.  dynahash chains
 * entries with raw pointers, simplehash is process-local and grows by
 * reallocation, and dshash would require switching to variable-amount stats
 * (64-bit key limit, unbounded DSA growth, no extension-visible enumeration,
 * and allocation inside emit_log_hook).  See "Design notes" in README.md.
 */
typedef struct PgStatLog
{
    uint32 magic;
    uint32 layout_version;
    int    max_entries;
    int    num_entries;
    char   data[FLEXIBLE_ARRAY_MEMBER];
} PgStatLog;

/*
 * Shared memory wrapper. LWLock + changecount + metadata + data. Metadata
 * fields (stat_reset_timestamp, n_dropped) live outside the copied stats
 * block so they can be read directly under the LWLock without the
 * changecount protocol. The data area holds one PgStatLog block.
 */
typedef struct PgStatLogShared
{
    LWLock      lock;
    uint32      changecount;
    TimestampTz stat_reset_timestamp;
    uint64      n_dropped;
    char        data[FLEXIBLE_ARRAY_MEMBER];
} PgStatLogShared;

/*
 * Connection lifecycle records. PostgreSQL logs them at LOG without an
 * errcode, so they are recognized by the function that emits them.
 */
typedef enum PgStatLogLifecycleEvent
{
    PGSTAT_LOG_EVENT_AUTHENTICATED,
    PGSTAT_LOG_EVENT_AUTHORIZED,
    PGSTAT_LOG_EVENT_DISCONNECTION,
    PGSTAT_LOG_NUM_EVENTS
} PgStatLogLifecycleEvent;

typedef struct PgStatLogLifecycleOrigin
{
    const char             *filename;
    const char             *funcname;
    PgStatLogLifecycleEvent event;
} PgStatLogLifecycleOrigin;

/* Keep in sync with check-upstream-anchors.pl */
static const PgStatLogLifecycleOrigin pg_stat_log_lifecycle_origins[] = {
    {"auth.c",     "set_authn_id",          PGSTAT_LOG_EVENT_AUTHENTICATED},
    {"auth.c",     "ClientAuthentication",  PGSTAT_LOG_EVENT_AUTHENTICATED},
    {"postinit.c", "PerformAuthentication", PGSTAT_LOG_EVENT_AUTHORIZED   },
    {"postgres.c", "log_disconnections",    PGSTAT_LOG_EVENT_DISCONNECTION},
};

/* Indexed by PgStatLogLifecycleEvent */
static const PgStatLogErrCode pg_stat_log_lifecycle_codes[] = {
    {PGSTAT_LOG_ERRCODE_CONNECTION_AUTHENTICATED, "connection_authenticated"},
    {PGSTAT_LOG_ERRCODE_CONNECTION_AUTHORIZED,    "connection_authorized"   },
    {PGSTAT_LOG_ERRCODE_DISCONNECTION,            "disconnection"           },
};

StaticAssertDecl(lengthof(pg_stat_log_lifecycle_codes) == PGSTAT_LOG_NUM_EVENTS,
                 "pg_stat_log_lifecycle_codes must match PgStatLogLifecycleEvent");

/*
 * GUC variables
 */
static bool pg_stat_log_enabled          = true;
static int  pg_stat_log_min_elevel       = WARNING;
static int  pg_stat_log_max              = PGSTAT_LOG_MAX_DEFAULT;
static bool pg_stat_log_compute_query_id = false;

/*
 * pg_stat_log_tracks_level — is this severity collected?
 */
static inline bool
pg_stat_log_tracks_level(int elevel)
{
    return pg_stat_log_enabled && elevel >= pg_stat_log_min_elevel;
}

/*
 * Computed sizes (set in _PG_init based on pg_stat_log.max_entries)
 */
static Size stats_block_size; /* one PgStatLog block */

/*
 * Hook state
 */
static shmem_startup_hook_type prev_shmem_startup_hook = NULL;
static emit_log_hook_type      prev_emit_log_hook      = NULL;
static bool                    in_emit_log_hook        = false;

/*
 * Connection events logged before the session's database and login role are
 * known; counted at the end of the startup transaction.
 */
static int pending_connection_events[PGSTAT_LOG_NUM_EVENTS];

/*
 * Accessor helpers
 */
#define PGSTAT_LOG_HEADS_OFFSET(max_entries) (sizeof(PgStatLogSlot) * (Size) (max_entries))

static inline PgStatLog *
pg_stat_log_get_stats(PgStatLogShared *shmem)
{
    return (PgStatLog *) shmem->data;
}

static inline PgStatLogSlot *
pg_stat_log_entries(PgStatLog *s)
{
    return (PgStatLogSlot *) s->data;
}

static inline int32 *
pg_stat_log_heads(PgStatLog *s)
{
    return (int32 *) (s->data + PGSTAT_LOG_HEADS_OFFSET(s->max_entries));
}

static inline Size
pg_stat_log_block_size(int max_entries)
{
    return offsetof(PgStatLog, data) + PGSTAT_LOG_HEADS_OFFSET(max_entries) +
           sizeof(int32) * (Size) max_entries;
}

StaticAssertDecl(offsetof(PgStatLog, data) % sizeof(int64) == 0,
                 "stats block payload must be 8-byte aligned");
StaticAssertDecl(sizeof(PgStatLogSlot) % sizeof(int64) == 0,
                 "entries must keep the heads array aligned");

/*
 * pg_stat_log_header_is_valid — can the header of the stats block be used?
 *
 * The block is restored from the stats file with a raw read, so its header
 * must match this build before max_entries is used to locate the payload.
 */
static inline bool
pg_stat_log_header_is_valid(const PgStatLog *s)
{
    return s->magic == PGSTAT_LOG_LAYOUT_MAGIC && s->layout_version == PGSTAT_LOG_LAYOUT_VERSION &&
           s->max_entries == pg_stat_log_max && s->num_entries >= 0 &&
           s->num_entries <= s->max_entries;
}

/*
 * pg_stat_log_block_is_valid — validate a persisted stats block
 *
 * The block is restored with a raw read, so check the header before using
 * max_entries to locate the payload, then verify that every chain index
 * points at a live slot.
 */
static bool
pg_stat_log_block_is_valid(PgStatLog *s)
{
    PgStatLogSlot *entries;
    int32         *heads;

    if (!pg_stat_log_header_is_valid(s))
        return false;

    entries = pg_stat_log_entries(s);
    heads   = pg_stat_log_heads(s);

    for (int i = 0; i < s->max_entries; i++)
    {
        if (heads[i] < -1 || heads[i] >= s->num_entries)
            return false;
    }

    for (int i = 0; i < s->num_entries; i++)
    {
        if (entries[i].next < -1 || entries[i].next >= s->num_entries)
            return false;
    }

    return true;
}

/*
 * pg_stat_log_validate_persisted — validate the restored block consistently
 *
 * Use the changecount protocol so a concurrent insert or reset cannot make a
 * healthy table look corrupt.  Logging is left to the caller: a log message
 * raised here could re-enter pg_stat_log_count() and write the changecount
 * while this read is in progress.
 */
static bool
pg_stat_log_validate_persisted(PgStatLogShared *shmem)
{
    PgStatLog *s = pg_stat_log_get_stats(shmem);
    uint32     cc_before;
    bool       valid;

    do
    {
        cc_before = pgstat_begin_changecount_read(&shmem->changecount);
        valid     = pg_stat_log_block_is_valid(s);
    } while (!pgstat_end_changecount_read(&shmem->changecount, cc_before));

    return valid;
}

/*
 * Errcode name lookup
 */
static int
pg_stat_log_errcode_cmp(const void *a, const void *b)
{
    const PgStatLogErrCode *ea = (const PgStatLogErrCode *) a;
    const PgStatLogErrCode *eb = (const PgStatLogErrCode *) b;

    if (ea->sqlerrcode < eb->sqlerrcode)
        return -1;
    if (ea->sqlerrcode > eb->sqlerrcode)
        return 1;
    return 0;
}

static const char *
pg_stat_log_errcode_name(int sqlerrcode)
{
    const PgStatLogErrCode  key = {sqlerrcode, NULL};
    const PgStatLogErrCode *found;

    for (int i = 0; i < PGSTAT_LOG_NUM_EVENTS; i++)
    {
        if (pg_stat_log_lifecycle_codes[i].sqlerrcode == sqlerrcode)
            return pg_stat_log_lifecycle_codes[i].name;
    }

    found = bsearch(&key,
                    pg_stat_log_errcodes,
                    lengthof(pg_stat_log_errcodes),
                    sizeof(PgStatLogErrCode),
                    pg_stat_log_errcode_cmp);

    return found != NULL ? found->name : NULL;
}

/*
 * Hash function for slot lookup — combines all key fields into a uint32
 * used to pick a chain bucket (hash % max_entries).
 */
static inline uint32
pg_stat_log_hash_key(const PgStatLogKey *key)
{
    uint32 h;

    h = murmurhash32((uint32) key->backend_type);
    h = hash_combine(h, murmurhash32((uint32) key->dboid));
    h = hash_combine(h, murmurhash32((uint32) key->userid));
    h = hash_combine(h, murmurhash32((uint32) key->elevel));
    h = hash_combine(h, murmurhash32((uint32) key->sqlerrcode));
    h = hash_combine(h, (uint32) murmurhash64((uint64) key->queryid));
    return h;
}

/*
 * pg_stat_log_slot_matches — does a slot hold the given key?
 */
static inline bool
pg_stat_log_slot_matches(const PgStatLogSlot *slot, const PgStatLogKey *key)
{
    return slot->backend_type == key->backend_type && slot->dboid == key->dboid &&
           slot->userid == key->userid && slot->elevel == key->elevel &&
           slot->sqlerrcode == key->sqlerrcode && slot->queryid == key->queryid;
}

/*
 * pg_stat_log_find_slot — find the slot for a key in a bucket chain
 *
 * Returns NULL when the key is not present. A slot only ever links to an
 * older one, so a link that leaves the live slots or fails to move to an
 * older slot means the chain is corrupt: *corrupt is set and NULL returned.
 */
static PgStatLogSlot *
pg_stat_log_find_slot(PgStatLog *s, uint32 bucket, const PgStatLogKey *key, bool *corrupt)
{
    PgStatLogSlot *entries = pg_stat_log_entries(s);
    int32          limit   = s->num_entries;
    int32          idx     = pg_stat_log_heads(s)[bucket];

    *corrupt = false;

    for (; idx != -1; idx = entries[idx].next)
    {
        PgStatLogSlot *slot;

        if (idx < 0 || idx >= limit)
        {
            *corrupt = true;
            return NULL;
        }

        slot = &entries[idx];
        if (pg_stat_log_slot_matches(slot, key))
            return slot;

        limit = idx;
    }

    return NULL;
}

/*
 * PgStat_KindInfo — callbacks and name are set statically; the size fields
 * are filled in dynamically by _PG_init.
 */
static void pg_stat_log_init_backend_cb(void);
static void pg_stat_log_init_shmem_cb(void *stats);
static void pg_stat_log_reset_all_cb(TimestampTz ts);
static void pg_stat_log_snapshot_cb(void);

static PgStat_KindInfo log_stats_kind = {
    .name            = PGSTAT_LOG_MODULE_NAME,
    .fixed_amount    = true,
    .write_to_file   = true,
    .init_backend_cb = pg_stat_log_init_backend_cb,
    .init_shmem_cb   = pg_stat_log_init_shmem_cb,
    .reset_all_cb    = pg_stat_log_reset_all_cb,
    .snapshot_cb     = pg_stat_log_snapshot_cb,
};

/*
 * pg_stat_log_reset_state — empty the stats block and reset its metadata
 *
 * Caller must hold shmem->lock in LW_EXCLUSIVE mode. Does not log, so it is
 * safe to call from paths that may already be inside emit_log_hook.
 */
static void
pg_stat_log_reset_state(PgStatLogShared *shmem, TimestampTz ts)
{
    PgStatLog *s = pg_stat_log_get_stats(shmem);

    Assert(LWLockHeldByMeInMode(&shmem->lock, LW_EXCLUSIVE));

    /*
     * After a stats file fails to load, the header holds whatever was read
     * from the file, so set max_entries from the GUC before it is used to
     * find the heads.
     */
    pgstat_begin_changecount_write(&shmem->changecount);
    s->magic          = PGSTAT_LOG_LAYOUT_MAGIC;
    s->layout_version = PGSTAT_LOG_LAYOUT_VERSION;
    s->max_entries    = pg_stat_log_max;
    s->num_entries    = 0;
    memset(pg_stat_log_heads(s), 0xFF, sizeof(int32) * (Size) s->max_entries);
    pgstat_end_changecount_write(&shmem->changecount);

    shmem->stat_reset_timestamp = ts;
    shmem->n_dropped            = 0;
}

/*
 * init_backend_cb — per-backend initialization
 *
 * Runs in every backend after the stats file has been loaded by the
 * startup process. The block is restored with a raw read, so validate its
 * header and chain indices before any lookup can use them. A failed load
 * goes through reset_all_cb instead, which rebuilds the block.
 */
static void
pg_stat_log_init_backend_cb(void)
{
    PgStatLogShared *shmem;

    shmem = (PgStatLogShared *) pgstat_get_custom_shmem_data(PGSTAT_KIND_LOG);

    if (!pg_stat_log_validate_persisted(shmem))
    {
        PgStatLog *s = pg_stat_log_get_stats(shmem);

        elog(LOG,
             "pg_stat_log: discarding persisted stats "
             "(magic 0x%x, layout %u, max_entries %d, num_entries %d)",
             s->magic,
             s->layout_version,
             s->max_entries,
             s->num_entries);

        LWLockAcquire(&shmem->lock, LW_EXCLUSIVE);

        pg_stat_log_reset_state(shmem, GetCurrentTimestamp());

        LWLockRelease(&shmem->lock);
    }
}

/*
 * init_shmem_cb — initialize shared memory
 *
 * Only runs in the postmaster (see StatsShmemInit), after the main LWLock
 * array has been set up. This is the first place it is safe to call
 * LWLockNewTrancheId(), which needs shared memory to exist.
 */
static void
pg_stat_log_init_shmem_cb(void *stats)
{
    PgStatLogShared *shmem = (PgStatLogShared *) stats;

#if PG_VERSION_NUM < 190000
    LWLockInitialize(&shmem->lock, LWLockNewTrancheId());
#else
    LWLockInitialize(&shmem->lock, LWLockNewTrancheId(PGSTAT_LOG_TRANCHE_NAME));
#endif

    LWLockAcquire(&shmem->lock, LW_EXCLUSIVE);
    pg_stat_log_reset_state(shmem, GetCurrentTimestamp());
    LWLockRelease(&shmem->lock);
}

/*
 * shmem_startup_hook — register the tranche name in every process.
 *
 * On fork-based platforms backends inherit the tranche ID and the
 * registration from the postmaster, but under EXEC_BACKEND each child has
 * to re-register, so do it unconditionally here. The tranche ID is read
 * from shared memory (initialized by the init_shmem_cb above).
 */
static void
pg_stat_log_shmem_startup(void)
{
    if (prev_shmem_startup_hook)
        prev_shmem_startup_hook();

#if PG_VERSION_NUM < 190000
    {
        PgStatLogShared *shmem = (PgStatLogShared *) pgstat_get_custom_shmem_data(PGSTAT_KIND_LOG);
        LWLockRegisterTranche(shmem->lock.tranche, PGSTAT_LOG_TRANCHE_NAME);
    }
#endif
}

/*
 * reset_all_cb — reset statistics
 *
 * Empty all bucket chains and reset num_entries so slots are reclaimed for
 * reuse. Otherwise, once max_entries is reached, a reset would not free
 * capacity for new distinct combinations.
 */
static void
pg_stat_log_reset_all_cb(TimestampTz ts)
{
    PgStatLogShared *shmem;

    shmem = (PgStatLogShared *) pgstat_get_custom_shmem_data(PGSTAT_KIND_LOG);

    LWLockAcquire(&shmem->lock, LW_EXCLUSIVE);

    pg_stat_log_reset_state(shmem, ts);

    LWLockRelease(&shmem->lock);
}

/*
 * snapshot_cb — build snapshot for reads
 */
static void
pg_stat_log_snapshot_cb(void)
{
    PgStatLogShared *shmem;
    PgStatLog       *snap;

    shmem = (PgStatLogShared *) pgstat_get_custom_shmem_data(PGSTAT_KIND_LOG);
    snap  = (PgStatLog *) pgstat_get_custom_snapshot_data(PGSTAT_KIND_LOG);

    /* Copy current stats via changecount protocol */
    pgstat_copy_changecounted_stats(snap,
                                    pg_stat_log_get_stats(shmem),
                                    stats_block_size,
                                    &shmem->changecount);
}

/*
 * pg_stat_log_count — record one log message in shared memory
 *
 * Acquires the LWLock, walks the hash bucket chain to find or create the
 * entry, increments the counter, and releases the lock. The chain walk is
 * O(1) expected (average chain length = load factor) for all of lookup,
 * insert, and drop, even when the table is full.
 */
static void
pg_stat_log_count(const PgStatLogKey *key)
{
    PgStatLogShared *shmem;
    PgStatLog       *s;
    PgStatLogSlot   *slot;
    int32           *heads;
    uint32           bucket;
    bool             corrupt;

    shmem = (PgStatLogShared *) pgstat_get_custom_shmem_data(PGSTAT_KIND_LOG);

    LWLockAcquire(&shmem->lock, LW_EXCLUSIVE);

    s = pg_stat_log_get_stats(shmem);

    /*
     * PostgreSQL logs a WARNING about a stats file it cannot parse before it
     * resets the block, so this can run on whatever the file held.
     */
    if (!pg_stat_log_header_is_valid(s))
        pg_stat_log_reset_state(shmem, GetCurrentTimestamp());

    bucket = pg_stat_log_hash_key(key) % s->max_entries;

    slot = pg_stat_log_find_slot(s, bucket, key, &corrupt);
    if (corrupt)
        pg_stat_log_reset_state(shmem, GetCurrentTimestamp());

    if (slot != NULL)
    {
        pgstat_begin_changecount_write(&shmem->changecount);
        slot->count++;
        pgstat_end_changecount_write(&shmem->changecount);
    }
    else if (s->num_entries < s->max_entries)
    {
        int32          newidx  = s->num_entries;
        PgStatLogSlot *newslot = &pg_stat_log_entries(s)[newidx];

        heads = pg_stat_log_heads(s);

        pgstat_begin_changecount_write(&shmem->changecount);
        newslot->backend_type = key->backend_type;
        newslot->dboid        = key->dboid;
        newslot->userid       = key->userid;
        newslot->elevel       = key->elevel;
        newslot->sqlerrcode   = key->sqlerrcode;
        newslot->queryid      = key->queryid;
        newslot->count        = 1;
        newslot->next         = heads[bucket];
        heads[bucket]         = newidx;
        s->num_entries++;
        pgstat_end_changecount_write(&shmem->changecount);
    }
    else
    {
        shmem->n_dropped++;
    }

    LWLockRelease(&shmem->lock);
}

/*
 * pg_stat_log_classify_lifecycle — recognize connection lifecycle records
 *
 * elog.c has already reduced edata->filename to its base name.
 */
static bool
pg_stat_log_classify_lifecycle(const ErrorData *edata, PgStatLogLifecycleEvent *event)
{
    if (edata->elevel != LOG || edata->sqlerrcode != ERRCODE_SUCCESSFUL_COMPLETION ||
        edata->filename == NULL || edata->funcname == NULL)
        return false;

    for (size_t i = 0; i < lengthof(pg_stat_log_lifecycle_origins); i++)
    {
        const PgStatLogLifecycleOrigin *origin = &pg_stat_log_lifecycle_origins[i];

        if (strcmp(edata->funcname, origin->funcname) == 0 &&
            strcmp(edata->filename, origin->filename) == 0)
        {
            *event = origin->event;
            return true;
        }
    }

    return false;
}

/*
 * pg_stat_log_record_message — count one message that reached the server log
 *
 * The connection authenticated/authorized records are logged before the
 * session's database and login role are known, so they are held until
 * pg_stat_log_startup_xact_cb. The disconnection record is logged after
 * ProcKill, when shared memory can no longer be locked, so
 * pg_stat_log_disconnect_cb counts it ahead of time instead.
 *
 * The query identifier is the one log_line_prefix's %Q prints: the current
 * top-level statement's, or the session's most recent one while idle.
 */
static void
pg_stat_log_record_message(ErrorData *edata)
{
    PgStatLogLifecycleEvent event;
    Oid                     userid;
    int                     sec_context;
    int64                   queryid = 0;
    PgStatLogKey            key;

    if (pg_stat_log_classify_lifecycle(edata, &event))
    {
        if (event != PGSTAT_LOG_EVENT_DISCONNECTION)
            pending_connection_events[event]++;
        return;
    }

    if (pg_stat_log_compute_query_id && IsQueryIdEnabled())
        queryid = pgstat_get_my_query_id();

    GetUserIdAndSecContext(&userid, &sec_context);

    key.backend_type = MyBackendType;
    key.dboid        = MyDatabaseId;
    key.userid       = userid;
    key.elevel       = edata->elevel;
    key.sqlerrcode   = edata->sqlerrcode;
    key.queryid      = queryid;

    pg_stat_log_count(&key);
}

/*
 * pg_stat_log_log_reaches_server — would a LOG record reach the server log?
 *
 * Mirrors is_log_level_output() in elog.c; check-upstream-anchors.pl
 * verifies in CI that the rule is unchanged.
 */
static bool
pg_stat_log_log_reaches_server(void)
{
#if PG_VERSION_NUM >= 190000
    int min_level = log_min_messages[MyBackendType];
#else
    int min_level = log_min_messages;
#endif

    return min_level == LOG || min_level <= ERROR;
}

/*
 * pg_stat_log_disconnect_cb — before_shmem_exit callback that counts the
 * disconnection record
 *
 * Runs before ShutdownPostgres, pgstat_shutdown_hook and ProcKill, while the
 * process still has its PGPROC, and applies the same conditions that decide
 * whether log_disconnections' record reaches the server log.
 */
static void
pg_stat_log_disconnect_cb(int code, Datum arg)
{
    /* PostgresMain installs log_disconnections only after InitPostgres() */
    if (!IsNormalProcessingMode())
        return;

    if (!pg_stat_log_tracks_level(LOG) || !pg_stat_log_log_reaches_server())
        return;

    {
        PgStatLogKey key = {
            .backend_type = MyBackendType,
            .dboid        = MyDatabaseId,
            .userid       = MyProc->roleId,
            .elevel       = LOG,
            .sqlerrcode   = PGSTAT_LOG_ERRCODE_DISCONNECTION,
            .queryid      = 0,
        };

        /* The record is written after MyBEEntry is cleared, so its %Q is 0 */
        pg_stat_log_count(&key);
    }
}

/*
 * pg_stat_log_startup_xact_cb — attribute connection lifecycle events
 *
 * The first transaction a client backend or walsender ends is the startup
 * transaction of InitPostgres(). It commits once the login role, the database
 * and the startup options are all set, or aborts when startup fails with a
 * FATAL error, in which case only part of the attribution may be known.
 * MyProc->roleId is the login role; it is set before the remaining login
 * checks can fail.
 */
static void
pg_stat_log_startup_xact_cb(XactEvent event, void *arg)
{
    if (event != XACT_EVENT_PRE_COMMIT && event != XACT_EVENT_ABORT)
        return;

    UnregisterXactCallback(pg_stat_log_startup_xact_cb, NULL);

    if (!IsExternalConnectionBackend(MyBackendType))
        return;

    {
        PgStatLogKey key = {
            .backend_type = MyBackendType,
            .dboid        = MyDatabaseId,
            .userid       = MyProc->roleId,
            .elevel       = LOG,
            .queryid      = 0,
        };

        for (int i = 0; i < PGSTAT_LOG_NUM_EVENTS; i++)
        {
            key.sqlerrcode = pg_stat_log_lifecycle_codes[i].sqlerrcode;
            for (; pending_connection_events[i] > 0; pending_connection_events[i]--)
                pg_stat_log_count(&key);
        }
    }

    /*
     * Log_disconnections is final from here on; a configuration reload does
     * not change it in a running backend.
     */
    if (event == XACT_EVENT_PRE_COMMIT && IsUnderPostmaster && Log_disconnections)
        before_shmem_exit(pg_stat_log_disconnect_cb, 0);
}

/*
 * emit_log_hook — intercept log messages for counting
 *
 * Forwards to the previous hook in the chain, except for a message logged
 * while counting and in a process that cannot reach pgstat shared memory
 * yet (the early returns below). Only counts the message if pg_stat_log is
 * enabled and the severity meets the threshold.
 */
static void
pg_stat_log_emit_hook(ErrorData *edata)
{
    /*
     * A message logged while counting re-enters this hook. Skip it entirely,
     * including the previous hook, so counting cannot recurse.
     */
    if (in_emit_log_hook)
        return;

    /*
     * pgstat shared memory might not be set up yet during early startup or
     * in auxiliary processes before attachment.
     */
    if ((!IsUnderPostmaster && IsPostmasterEnvironment) || !MyProc)
        return;

    in_emit_log_hook = true;
    PG_TRY();
    {
        if (prev_emit_log_hook)
            prev_emit_log_hook(edata);

        if (pg_stat_log_tracks_level(edata->elevel))
            pg_stat_log_record_message(edata);
    }
    PG_FINALLY();
    {
        in_emit_log_hook = false;
    }
    PG_END_TRY();
}

/*
 * server_message_level_options was introduced in commit
 * https://github.com/postgres/postgres/commit/0a20ff54f5e6
 * but only exported for use by extensions in
 * https://github.com/postgres/postgres/commit/38e0190ced71,
 * which will ship in PostgreSQL 19.
 */
#if PG_VERSION_NUM < 190000
static const struct config_enum_entry server_message_level_options[] = {
    {"debug5",  DEBUG5,  false},
    {"debug4",  DEBUG4,  false},
    {"debug3",  DEBUG3,  false},
    {"debug2",  DEBUG2,  false},
    {"debug1",  DEBUG1,  false},
    {"debug",   DEBUG2,  true },
    {"info",    INFO,    false},
    {"notice",  NOTICE,  false},
    {"warning", WARNING, false},
    {"error",   ERROR,   false},
    {"log",     LOG,     false},
    {"fatal",   FATAL,   false},
    {"panic",   PANIC,   false},
    {NULL,      0,       false}
};
#endif

/*
 * Module initialization
 */
void
_PG_init(void)
{
    Size shared_size;

    if (!process_shared_preload_libraries_in_progress)
        ereport(ERROR,
                (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
                 errmsg("pg_stat_log must be loaded via "
                        "shared_preload_libraries")));

    /* Define GUCs before computing sizes */
    DefineCustomBoolVariable("pg_stat_log.enabled",
                             "Enable collection of log statistics.",
                             NULL,
                             &pg_stat_log_enabled,
                             true,
                             PGC_SUSET,
                             0,
                             NULL,
                             NULL,
                             NULL);

    DefineCustomEnumVariable("pg_stat_log.min_error_level",
                             "Minimum error level to track.",
                             NULL,
                             &pg_stat_log_min_elevel,
                             WARNING,
                             server_message_level_options,
                             PGC_SUSET,
                             0,
                             NULL,
                             NULL,
                             NULL);

    DefineCustomIntVariable("pg_stat_log.max_entries",
                            "Maximum number of distinct log entry "
                            "combinations to track.",
                            NULL,
                            &pg_stat_log_max,
                            PGSTAT_LOG_MAX_DEFAULT,
                            PGSTAT_LOG_MIN_ENTRIES,
                            PGSTAT_LOG_MAX_ENTRIES,
                            PGC_POSTMASTER,
                            0,
                            NULL,
                            NULL,
                            NULL);

    DefineCustomBoolVariable("pg_stat_log.compute_query_id",
                             "Tracks log messages per query identifier.",
                             "Has no effect when compute_query_id is off. With auto, "
                             "pg_stat_log enables query identifier computation.",
                             &pg_stat_log_compute_query_id,
                             false,
                             PGC_POSTMASTER,
                             0,
                             NULL,
                             NULL,
                             NULL);

    MarkGUCPrefixReserved(PGSTAT_LOG_MODULE_NAME);

    /* Like pg_stat_statements; a no-op when compute_query_id is off */
    if (pg_stat_log_compute_query_id)
        EnableQueryId();

    /* Compute sizes based on pg_stat_log.max_entries */
    stats_block_size = pg_stat_log_block_size(pg_stat_log_max);

    shared_size = offsetof(PgStatLogShared, data) + stats_block_size;

    /* Fill in the runtime fields; the callbacks and name are set statically */
    log_stats_kind.shared_size     = shared_size;
    log_stats_kind.shared_data_off = offsetof(PgStatLogShared, data);
    log_stats_kind.shared_data_len = stats_block_size;

    pgstat_register_kind(PGSTAT_KIND_LOG, &log_stats_kind);

    /*
     * Install shmem_startup_hook so every process registers the LWLock
     * tranche name (needed for EXEC_BACKEND; harmless on fork).
     */
    prev_shmem_startup_hook = shmem_startup_hook;
    shmem_startup_hook      = pg_stat_log_shmem_startup;

    /* Install emit_log_hook */
    prev_emit_log_hook = emit_log_hook;
    emit_log_hook      = pg_stat_log_emit_hook;

    /* Attribute connection lifecycle events once backend startup completes */
    RegisterXactCallback(pg_stat_log_startup_xact_cb, NULL);
}

/*
 * SQL-callable functions
 */
PG_FUNCTION_INFO_V1(pg_stat_log_data);
PG_FUNCTION_INFO_V1(pg_stat_log_data_0_3);

/*
 * Column helpers for pg_stat_log_data_internal(). Each appends one value to
 * the row under construction, marking the column NULL when needed.
 */
static inline void
pg_stat_log_put_text(Datum *values, bool *nulls, int *col, const char *value)
{
    if (value != NULL)
        values[*col] = CStringGetTextDatum(value);
    else
        nulls[*col] = true;
    (*col)++;
}

static inline void
pg_stat_log_put_oid(Datum *values, bool *nulls, int *col, Oid value)
{
    if (OidIsValid(value))
        values[*col] = ObjectIdGetDatum(value);
    else
        nulls[*col] = true;
    (*col)++;
}

static inline void
pg_stat_log_put_int64(Datum *values, bool *nulls, int *col, int64 value, bool isnull)
{
    if (!isnull)
        values[*col] = Int64GetDatum(value);
    else
        nulls[*col] = true;
    (*col)++;
}

/*
 * pg_stat_log_data_internal
 *		Return all tracked log statistics as a set of rows, with the columns
 *		of the given extension version.
 */
static void
pg_stat_log_data_internal(FunctionCallInfo fcinfo, PgStatLogApiVersion api_version)
{
    ReturnSetInfo *rsinfo = (ReturnSetInfo *) fcinfo->resultinfo;
    PgStatLog     *snap;
    PgStatLogSlot *entries;
    int            expected_cols;
    int            i;

    pgstat_snapshot_fixed(PGSTAT_KIND_LOG);
    snap = (PgStatLog *) pgstat_get_custom_snapshot_data(PGSTAT_KIND_LOG);

    InitMaterializedSRF(fcinfo, 0);

    expected_cols =
        api_version == PGSTAT_LOG_V0_1 ? PGSTAT_LOG_DATA_COLS_V0_1 : PGSTAT_LOG_DATA_COLS_V0_3;
    if (rsinfo->setDesc->natts != expected_cols)
        elog(ERROR, "incorrect number of output arguments");

    entries = pg_stat_log_entries(snap);

    for (i = 0; i < snap->num_entries; i++)
    {
        Datum          values[PGSTAT_LOG_DATA_COLS];
        bool           nulls[PGSTAT_LOG_DATA_COLS] = {0};
        int            col                         = 0;
        PgStatLogSlot *slot                        = &entries[i];

        if (slot->count <= 0)
            continue;

        pg_stat_log_put_text(values, nulls, &col, GetBackendTypeDesc(slot->backend_type));
        pg_stat_log_put_oid(values, nulls, &col, slot->dboid);
        pg_stat_log_put_oid(values, nulls, &col, slot->userid);

        if (api_version >= PGSTAT_LOG_V0_3)
            pg_stat_log_put_int64(values, nulls, &col, slot->queryid, slot->queryid == 0);

        pg_stat_log_put_text(values, nulls, &col, error_severity(slot->elevel));
        pg_stat_log_put_text(values, nulls, &col, unpack_sql_state(slot->sqlerrcode));
        pg_stat_log_put_text(values, nulls, &col, pg_stat_log_errcode_name(slot->sqlerrcode));

        values[col++] = Int64GetDatum(slot->count);

        Assert(col == expected_cols);
        tuplestore_putvalues(rsinfo->setResult, rsinfo->setDesc, values, nulls);
    }
}

/*
 * pg_stat_log_data()
 *		The 0.1 definition, without query_id. Databases where the extension
 *		has not been updated to 0.3 still call it.
 */
Datum
pg_stat_log_data(PG_FUNCTION_ARGS)
{
    pg_stat_log_data_internal(fcinfo, PGSTAT_LOG_V0_1);
    return (Datum) 0;
}

/*
 * pg_stat_log_data_0_3()
 *		The 0.3 definition, with query_id.
 */
Datum
pg_stat_log_data_0_3(PG_FUNCTION_ARGS)
{
    pg_stat_log_data_internal(fcinfo, PGSTAT_LOG_V0_3);
    return (Datum) 0;
}

PG_FUNCTION_INFO_V1(pg_stat_log_reset);

/*
 * pg_stat_log_reset()
 *		Reset all tracked log statistics.
 */
Datum
pg_stat_log_reset(PG_FUNCTION_ARGS)
{
    pgstat_reset_of_kind(PGSTAT_KIND_LOG);

    PG_RETURN_VOID();
}

PG_FUNCTION_INFO_V1(pg_stat_log_info);

/*
 * pg_stat_log_info()
 *		Return metadata about the pg_stat_log shared memory area:
 *		max_entries capacity, current num_entries, number of dropped
 *		messages due to capacity, and the last reset timestamp.
 */
Datum
pg_stat_log_info(PG_FUNCTION_ARGS)
{
    ReturnSetInfo   *rsinfo = (ReturnSetInfo *) fcinfo->resultinfo;
    PgStatLogShared *shmem;
    PgStatLog       *s;
    Datum            values[4];
    bool             nulls[4] = {0};

    InitMaterializedSRF(fcinfo, 0);

    shmem = (PgStatLogShared *) pgstat_get_custom_shmem_data(PGSTAT_KIND_LOG);
    s     = pg_stat_log_get_stats(shmem);

    LWLockAcquire(&shmem->lock, LW_SHARED);

    /*
     * max_entries and num_entries sit inside the changecounted stats block,
     * but every writer holds this lock exclusively, so a shared lock is
     * enough to read a consistent header here.
     */
    values[0] = Int32GetDatum(s->max_entries);
    values[1] = Int32GetDatum(s->num_entries);
    values[2] = Int64GetDatum((int64) shmem->n_dropped);
    values[3] = TimestampTzGetDatum(shmem->stat_reset_timestamp);
    LWLockRelease(&shmem->lock);

    tuplestore_putvalues(rsinfo->setResult, rsinfo->setDesc, values, nulls);

    return (Datum) 0;
}
