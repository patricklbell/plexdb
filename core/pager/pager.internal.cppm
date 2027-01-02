module;
#include <coroutine>
module plexdb.pager:internal;

import :core;

import plexdb.base;
import plexdb.coroutine;
import plexdb.pager.types;
import plexdb.plugin;

// Functions shared by the pager's implementation units, each defined in the unit named above it.
// They take only the parts of the pager they use; those that order several concerns (commit,
// flush, checkpoint, open) take the `Pager`.
namespace plexdb::pager {
    extern plugin::Producer pager_producer;

    // ========================================================================
    // pager.versions.cpp
    // ========================================================================
    VersionNode* alloc_version(PageVersions& versions, U64 seq, bool zero);
    void         free_version(PageVersions& versions, VersionNode* node);
    VersionNode* version_at(const CachedPage& page, U64 snap);
    // drops the versions of `idx` that no snapshot, current or future, selects
    void trim(PageVersions& versions, CachedPage& page, U64 idx, const Readers& readers, const Watermarks& marks, const CheckpointState& checkpoint);
    // frees evicted versions no reader can still hold
    void release_retired(PageVersions& versions, const Readers& readers);
    void evict_if_needed(PageVersions& versions, const Readers& readers, const Watermarks& marks, const CheckpointState& checkpoint);
    // @note node memory is the arena's, released with the pager
    void free_all(PageVersions& versions, WriteState& writer);
    // `idx` with its first version, which the cache takes over
    CachedPage* add_page(PageVersions& versions, U64 idx, VersionNode* node);
    // the committed versions of `idx`, loading the durable copy on a miss
    coroutine::Task<CachedPage*> cached_page(PageVersions& versions, Storage& storage, U64 idx);

    // ========================================================================
    // pager.readers.cpp
    // ========================================================================
    U32         open_reader(Readers& readers, U64 snap);
    ReaderSlot& reader_at(Readers& readers, U32 slot, U32 generation);
    void        end_reader(Readers& readers, U32 slot);
    // the oldest snapshot any reader, current or future, can select a version for
    U64 horizon(const Readers& readers, const Watermarks& marks);
    // whether a reader may have a snapshot in [from, to)
    bool has_snapshot_within(const Readers& readers, U64 from, U64 to);
    bool checkpoint_holds(const CheckpointState& checkpoint, U64 idx);

    // ========================================================================
    // pager.write.cpp
    // ========================================================================
    coroutine::Task<> lock_writer(WriteState& writer, const Watermarks& marks);
    // `idx` as the writer sees it; the first access with `write` moves it to a private copy
    coroutine::Task<const U8*> read_page(const WriteState& writer, PageVersions& versions, Storage& storage, U64 idx);
    coroutine::Task<U8*>       write_page(WriteState& writer, PageVersions& versions, Storage& storage, U64 idx);
    // gives `idx` a zeroed, dirty private copy without reading it
    void write_zeroed_page(WriteState& writer, PageVersions& versions, U64 idx);
    U64  written_page_count(const WriteState& writer);
    // publishes the writer's pages as versions `seq`, adding them to the open batch if given
    void publish(WriteState& writer, PageVersions& versions, const Readers& readers, const Watermarks& marks, const CheckpointState& checkpoint, U64 seq, CommitQueue* commits);
    void release_private_pages(WriteState& writer, PageVersions& versions);
    // ends the write transaction once its pages are published or released
    void unlock_writer(WriteState& writer, PageVersions& versions, const Readers& readers, const Watermarks& marks, const CheckpointState& checkpoint);
    void rollback_transaction(Pager& pager);

    // ========================================================================
    // pager.freemap.cpp
    // ========================================================================
    coroutine::Task<U64> allocate_page(WriteState& writer, PageVersions& versions, Storage& storage);
    coroutine::Task<>    free_page(WriteState& writer, PageVersions& versions, Storage& storage, U64 idx);
    // after a rollback, blocks the transaction filled may have free pages again
    void reopen_written_blocks(WriteState& writer, const PageVersions& versions);

    // ========================================================================
    // pager.commit.cpp
    // ========================================================================
    coroutine::Task<> wait_durable(CommitQueue& commits, const Watermarks& marks, U64 seq);
    // waits until the open batch takes another transaction
    coroutine::Task<>    wait_for_room(CommitQueue& commits, const Config& config, U64 page_size);
    coroutine::Task<U64> commit_transaction(Pager& pager);

    // ========================================================================
    // pager.checkpoint.cpp
    // ========================================================================
    U32               begin_checkpoint(Pager& pager);
    coroutine::Task<> checkpoint_segment(Pager& pager, U32 segment);
    void              start_background_checkpoint(Pager& pager);

    // ========================================================================
    // pager.open.cpp
    // ========================================================================
    Extent make_extent(U64 page_count);
    // the page count of the db file
    coroutine::Task<U64> read_extent(Storage& storage);
}
