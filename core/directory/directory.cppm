module;
#include <coroutine>

export module plexdb.directory;

import plexdb.base;
import plexdb.coroutine;
import plexdb.pager;

using namespace plexdb;

// The database's named entry points: a B-tree from a name to a U64, usually the header page of
// the structure the name owns. Its header page is stored at the start of pager::ROOT_PAGE.
export namespace plexdb::directory {
    constexpr U16 MAX_NAME_LENGTH = 255;

    // Creates the directory if the database has none yet.
    coroutine::Task<void> ensure(pager::WriteHandle tx);

    // @note an empty result also when the database has no directory
    coroutine::Task<Optional<U64>> find(pager::ReadHandle tx, String8 name);
    coroutine::Task<Optional<U64>> find(pager::WriteHandle tx, String8 name);

    // @note requires `ensure`
    coroutine::Task<void> set(pager::WriteHandle tx, String8 name, U64 value);
    coroutine::Task<bool> remove(pager::WriteHandle tx, String8 name);
}
