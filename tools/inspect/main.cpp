// Serves a database's B-trees and blobs as web pages, read through the engine's own code.
#include <coroutine>
#include <initializer_list>

import plexdb.base;
import plexdb.aio;
import plexdb.argparse;
import plexdb.blob;
import plexdb.btree;
import plexdb.btree.node;
import plexdb.btree.slots;
import plexdb.btree.types;
import plexdb.coroutine;
import plexdb.debug;
import plexdb.directory;
import plexdb.dynamic.containers;
import plexdb.dynamic.shared_list;
import plexdb.os;
import plexdb.pager;
import plexdb.pager.types;
import plexdb.threads;

import cql.column_types;
import cql.engine.schema;
import cql.engine.schema.store;
import cql.engine.storage.cells;
import cql.engine.storage.clustering_compare;
import cql.engine.storage.rows;
import cql.language.codec;
import cql.language.column_value;
import cql.language.types;
import keyvalue.engine;

using namespace plexdb;

namespace {
    constexpr U64 MAX_HEX_BYTES    = 16_kb;
    constexpr U64 MAX_LISTED_PAGES = 64;

    enum class Entry : U8 {
        Number,    // name → U64
        KeyValue,  // hash, id → blob
        Partition, // PartitionEntry
        Row,       // clustering key → row blob
        Index,     // IndexEntry
        Blob,      // partition key → deletions blob
    };

    using KeySpecs = DynamicArray<cql::clustering_compare::ClusteringColumnSpec>;

    struct Tree {
        Entry                     entry = Entry::Number;
        AutoString8               name;
        U64                       header_page = 0;       // 0: one tree per partition, found through its entry
        const cql::schema::Table* table       = nullptr; // these two when it is a CQL tree
        const KeySpecs*           key_specs   = nullptr;
    };

    struct Inspector {
        Pager               pager;
        cql::schema::Schema schema;
        DynamicArray<Tree>  trees; // the clustering tree of a table follows its partition tree
    };

    using VarlenKey = btree::VarlenKeyPolicy<>;
    using HashKey   = keyvalue::engine::IndexKeyPolicy;
    using Value     = btree::FixedValuePolicy<sizeof(U64)>; // @note varlen-key leaves store their own value lengths

    // ========================================================================
    // html
    // ========================================================================
    constexpr char PAGE_HEAD[] = R"(<!doctype html><meta charset=utf-8><title>plexdb inspect</title><style>
:root{color-scheme:light dark}body{font:13px/1.5 monospace;margin:1em}
details>:not(summary){margin-left:1.5em}summary{cursor:pointer;white-space:pre}summary:hover{background:#8883}
pre{margin:0}td,th{padding:0 1em 0 0;text-align:left;vertical-align:top}i{opacity:.6;font-style:normal}
</style><script>
addEventListener('toggle', async e => {
  const d = e.target, src = d.dataset.src
  if (!d.open || !src) return
  delete d.dataset.src
  const body = document.createElement('div')
  d.append(body)
  try {
    const r = await fetch(src)
    body.innerHTML = r.ok ? await r.text() : 'error ' + r.status
  } catch (error) { body.textContent = error + ' (the inspector stopped, see its terminal)' }
}, true)
</script>
)";

    AutoString8 escaped(String8 text) {
        AutoString8 out;
        U64         start = 0;
        for (U64 i = 0; i < text.length; i++) {
            char        c           = text[i];
            const char* replacement = c == '<' ? "&lt;" : c == '&' ? "&amp;"
                                                    : U8(c) < ' '  ? "."
                                                                   : nullptr;
            if (replacement != nullptr) {
                out += slice(text, start, i);
                out += String8(replacement);
                start = i + 1;
            }
        }
        out += slice(text, start, text.length);
        return out;
    }

    // a closed element whose content is requested from `src` when it is first opened
    AutoString8 lazy(const AutoString8& src, const AutoString8& summary) {
        return "<details data-src='"_as + src + "'><summary>" + summary + "</summary></details>";
    }

    AutoString8 path(const char* view, U64 a, U64 b, U64 c) {
        return "/"_as + String8(view) + "/" + to_str(a) + "/" + to_str(b) + "/" + to_str(c);
    }

    AutoString8 page_link(U64 page) {
        return lazy(path("page", page, 0, 0), "<i>raw page "_as + to_str(page) + "</i>");
    }

    AutoString8 blob_link(U64 page) {
        return lazy(path("blob", page, 0, 0), "blob "_as + to_str(page));
    }

    AutoString8 hex_dump(const U8* data, U64 length) {
        AutoString8 out = "<pre>"_as;
        for (U64 offset = 0; offset < min(length, MAX_HEX_BYTES); offset += 16) {
            U64         count = min(length - offset, 16_u64);
            AutoString8 line  = fmt("%06x  ", U32(offset));
            AutoString8 text;
            for (U64 i = 0; i < 16; i++) {
                line += i < count ? bytes_to_hex(data + offset + i, 1) + " " : "   "_as;
            }
            for (U64 i = 0; i < count; i++) {
                char c = char(data[offset + i]);
                push_back(text, c >= ' ' && c <= '~' ? c : '.');
            }
            out += line + " " + escaped(text) + "\n";
        }
        if (length > MAX_HEX_BYTES) {
            out += "first "_as + to_str(MAX_HEX_BYTES) + " of " + to_str(length) + " bytes\n";
        }
        return out + "</pre>";
    }

    // ========================================================================
    // trees
    // ========================================================================
    AutoString8 key_text(const Tree& tree, TArrayView<const U8, U16> key) {
        if (tree.entry == Entry::Number) {
            return escaped(String8{key.ptr, key.length});
        }
        if (tree.entry == Entry::KeyValue) {
            auto k = os::memory_cast<keyvalue::engine::IndexKey>(key.ptr);
            return fmt("hash %016llx id %llu", static_cast<unsigned long long>(k.hash), static_cast<unsigned long long>(k.id));
        }
        AutoString8 out;
        U64         offset = 0;
        for (U64 i = 0; i < tree.key_specs->length && offset < key.length; i++) {
            const cql::type::Type& type = (*tree.key_specs)[i].type;
            U64                    size = cql::codec::stored_size(key.ptr + offset, type);
            out += (i > 0 ? " | "_as : ""_as) + escaped(to_str(cql::codec::decode_stored(key.ptr + offset, size, type), type));
            offset += size;
        }
        return out;
    }

    coroutine::Task<AutoString8> tree_html(Inspector& db, pager::ReadHandle tx, U64 tree_idx, U64 header_page) {
        const auto& header = *reinterpret_cast<const btree::Header*>(co_await pager::rpage(tx, header_page));
        co_return lazy(
            path("node", tree_idx, header.root, header.depth),
            db.trees[tree_idx].name + " <i>header " + to_str(header_page) + " root " + to_str(header.root) + " depth " + to_str(header.depth) + " size " + to_str(header.size) + "</i>"
        );
    }

    coroutine::Task<AutoString8> value_html(Inspector& db, pager::ReadHandle tx, U64 tree_idx, const U8* value) {
        U64 number = os::memory_cast<U64>(value);
        switch (db.trees[tree_idx].entry) {
            case Entry::Number:
                co_return to_str(number);
            case Entry::KeyValue:
            case Entry::Blob:
                co_return blob_link(number);
            case Entry::Row:
                co_return lazy(path("row", tree_idx, number, 0), "row "_as + to_str(number));
            case Entry::Partition: {
                auto        entry = os::memory_cast<cql::schema::PartitionEntry>(value);
                AutoString8 out;
                if (entry.static_page != 0) {
                    out += lazy(path("row", tree_idx, 0, entry.static_page), "static row "_as + to_str(entry.static_page));
                }
                if (entry.data_page != 0 && cql::schema::has_clustering_keys(*db.trees[tree_idx].table)) {
                    out += co_await tree_html(db, tx, tree_idx + 1, entry.data_page);
                } else if (entry.data_page != 0) {
                    out += lazy(path("row", tree_idx, entry.data_page, 0), "row "_as + to_str(entry.data_page));
                }
                co_return out;
            }
            case Entry::Index: {
                auto        entry = os::memory_cast<cql::schema::IndexEntry>(value);
                AutoString8 out;
                if (entry.static_page != 0) {
                    out += lazy(path("row", tree_idx, 0, entry.static_page), "static row "_as + to_str(entry.static_page));
                }
                if (entry.row_page != 0) {
                    out += lazy(path("row", tree_idx, entry.row_page, 0), "row "_as + to_str(entry.row_page));
                }
                co_return out;
            }
        }
        co_return ""_as;
    }

    // `height` is the number of levels below the node
    template<btree::KeyPolicy KP>
    coroutine::Task<AutoString8> node_html(Inspector& db, pager::ReadHandle tx, U64 tree_idx, U64 page, U64 height) {
        const Tree& tree      = db.trees[tree_idx];
        U32         node_size = U32(pager::page_size(db.pager));
        const auto* node      = reinterpret_cast<const btree::Node*>(co_await pager::rpage(tx, page));
        auto        summary   = [&](const auto& slots) {
            return "<div><i>"_as + (height > 0 ? "internal"_as : "leaf"_as) + " page " + to_str(page) + " keys " + to_str(node->key_count) + " prev " + to_str(node->prev) + " next " + to_str(node->next) + " free " + to_str(btree::free_bytes(slots)) + "/" + to_str(btree::capacity_bytes(slots)) + " bytes</i></div>" + page_link(page);
        };

        AutoString8 out;
        if (height > 0) {
            const auto slots = btree::internal_page(node, node_size, KP{});
            out              = summary(slots);
            for (U64 i = 0; i <= node->key_count; i++) {
                U64         child = btree::child_at(slots, btree::CountType(i));
                AutoString8 from  = i > 0 ? "≥ "_as + key_text(tree, btree::key_at(slots, btree::CountType(i - 1))) : "first"_as;
                out += lazy(path("node", tree_idx, child, height - 1), from + " <i>node " + to_str(child) + "</i>");
            }
        } else {
            const auto slots = btree::leaf_page(node, node_size, KP{}, Value{});
            out              = summary(slots);
            for (btree::CountType i = 0; i < node->key_count; i++) {
                out += "<details><summary>"_as + key_text(tree, btree::key_at(slots, i)) + "</summary><div>" + co_await value_html(db, tx, tree_idx, btree::value_at(slots, i).ptr) + "</div></details>";
            }
        }
        co_return out;
    }

    // ========================================================================
    // blobs
    // ========================================================================
    AutoString8 page_list(const char* label, TArrayView<U64, U64> pages) {
        AutoString8 out = "<div><i>"_as + String8(label) + " pages (" + to_str(pages.length) + "):";
        for (U64 i = 0; i < min(pages.length, MAX_LISTED_PAGES); i++) {
            out += " "_as + to_str(pages[i]);
        }
        return out + (pages.length > MAX_LISTED_PAGES ? " …"_as : ""_as) + "</i></div>";
    }

    coroutine::Task<AutoString8> blob_html(pager::ReadHandle tx, U64 page) {
        blob::BlobDynamicPaged<pager::ReadHandle> blob;
        co_await blob::load(blob, tx, page);
        DynamicArray<U8> bytes;
        resize(bytes, min(blob.size_bytes, MAX_HEX_BYTES + 1));
        co_await blob::get(blob, bytes.ptr, bytes.length);
        co_return "<div><i>size "_as + to_str(blob.size_bytes) + "</i></div>" + page_list("data", blob.data_pages) + page_list("header", blob.header_pages) + page_link(page) + hex_dump(bytes.ptr, bytes.length);
    }

    AutoString8 time_text(S64 ts) {
        return ts == cql::cells::NO_TIMESTAMP ? "-"_as : to_str(ts);
    }

    coroutine::Task<AutoString8> row_html(pager::ReadHandle tx, const cql::schema::Table* table, U64 page, U64 static_page) {
        cql::cells::Row row = co_await cql::engine::read_row_cells(tx, table, page, static_page);
        AutoString8     out = "<div><i>marker "_as + time_text(row.marker.ts_us) + " expiry " + to_str(row.marker.expiry_ms) + " deletion " + time_text(row.deletion.ts_us) + "</i></div>";
        out += "<table><tr><th>slot<th>column<th>type<th>ts us<th>dead from ms<th>flags<th>value";
        for (U64 i = 0; i < table->cols.length; i++) {
            const cql::schema::Column&    column     = table->cols[i];
            const cql::cells::CellHeader& cell       = row.cells[i];
            bool                          stores_key = column.key_kind == cql::schema::KeyKind::PartitionKey && (page == 0 || !cql::schema::has_clustering_keys(*table));
            if (!stores_key && !cql::cells::is_written(cell)) {
                continue;
            }
            AutoString8 flags = (cell.flags & cql::cells::CELL_TOMBSTONE ? "tombstone "_as : ""_as) + (cell.flags & cql::cells::CELL_EXPIRING ? "expiring "_as : ""_as) + (cell.flags & cql::cells::CELL_EMPTY ? "empty "_as : ""_as) + (column.dropped ? "dropped"_as : ""_as);
            out += "<tr><td>"_as + to_str(i) + "<td>" + escaped(column.name) + "<td>" + escaped(to_str(column.type)) + "<td>" + time_text(cell.ts_us) + "<td>" + to_str(cell.dead_from_ms) + "<td>" + flags + "<td>" + escaped(to_str(row.values[i], column.type));
        }
        co_return out + "</table>" + blob_link(max(page, static_page));
    }

    // ========================================================================
    // database
    // ========================================================================
    void add_table_trees(Inspector& db, const cql::schema::Keyspace& keyspace, const cql::schema::Table& table) {
        if (table.partition_page == 0) {
            return;
        }
        AutoString8 name = escaped(keyspace.name + "." + table.name);
        push_back(db.trees, Tree{.entry = Entry::Partition, .name = name, .header_page = table.partition_page, .table = &table, .key_specs = &table.partition_key_specs});
        if (cql::schema::has_clustering_keys(table)) {
            push_back(db.trees, Tree{.entry = Entry::Row, .name = "clustering"_as, .table = &table, .key_specs = &table.clustering_key_specs});
        }
        if (table.deletions_page != 0) {
            push_back(db.trees, Tree{.entry = Entry::Blob, .name = name + " deletions", .header_page = table.deletions_page, .table = &table, .key_specs = &table.partition_key_specs});
        }
        for (const cql::schema::Index& index : table.indexes) {
            push_back(db.trees, Tree{.entry = Entry::Index, .name = name + " index " + escaped(index.name), .header_page = index.btree_page, .table = &table, .key_specs = &index.key_specs});
        }
    }

    // false when the files hold no database
    coroutine::Task<bool> open(Inspector& db, aio::FileIOContext& io, pager::PagerOptions options) {
        if (co_await pager::open(db.pager, io, options)) {
            co_return false;
        }
        pager::ReadTx tx = co_await pager::begin_read(db.pager);

        U64 directory_page = os::memory_cast<U64>(co_await pager::rpage(tx.handle, pager::ROOT_PAGE));
        if (directory_page != 0) {
            push_back(db.trees, Tree{.entry = Entry::Number, .name = "directory"_as, .header_page = directory_page});
        }
        if (Optional<U64> page = co_await directory::find(tx.handle, keyvalue::engine::DATABASE_0)) {
            push_back(db.trees, Tree{.entry = Entry::KeyValue, .name = "keyvalue"_as, .header_page = *page});
        }
        Optional<U64> format = co_await directory::find(tx.handle, "cql.format");
        if (format && *format != cql::schema::SCHEMA_FORMAT_VERSION) {
            println("schema format ", to_str(*format), " is not this build's, ", to_str(cql::schema::SCHEMA_FORMAT_VERSION), ": showing the directory only");
        } else if (format) {
            db.schema = co_await cql::schema::store::load(tx.handle);
            for (bool builtin : {false, true}) {
                for (const cql::schema::Keyspace& keyspace : db.schema.keyspaces) {
                    if (keyspace.builtin == builtin) {
                        for (const cql::schema::Table& table : keyspace.tbls) {
                            add_table_trees(db, keyspace, table);
                        }
                    }
                }
            }
        }
        co_return true;
    }

    coroutine::Task<AutoString8> index_html(Inspector& db, pager::ReadHandle tx) {
        AutoString8 out = String8(PAGE_HEAD) + "<div><i>page size "_as + to_str(pager::page_size(db.pager)) + " pages " + to_str(db.pager.writer.extent) + "</i></div>";
        for (U64 i = 0; i < db.trees.length; i++) {
            if (db.trees[i].header_page != 0) {
                out += co_await tree_html(db, tx, i, db.trees[i].header_page);
            }
        }
        co_return out;
    }

    // ========================================================================
    // http
    // ========================================================================
    // the response to the path /view/a/b/c, empty when there is no such page
    coroutine::Task<AutoString8> respond(Inspector& db, String8 url) {
        pager::ReadTx           tx = co_await pager::begin_read(db.pager);
        CappedArray<String8, 5> parts;
        U64                     start = 0;
        while (parts.cap < 5 && start <= url.length) {
            Optional<U64> end = find(url, '/', start);
            push_back(parts, slice(url, start, end ? *end : url.length));
            start = (end ? *end : url.length) + 1;
        }
        if (url == "/") {
            co_return co_await index_html(db, tx.handle);
        }
        if (parts.cap != 5) {
            co_return ""_as;
        }
        String8 view    = parts[1];
        U64     a       = u64_from_str(parts[2]);
        U64     b       = u64_from_str(parts[3]);
        U64     c       = u64_from_str(parts[4]);
        U64     extent  = db.pager.writer.extent;
        bool    is_page = a > 0 && a < extent;
        bool    is_tree = a < db.trees.length && b < extent;
        if (view == "page" && is_page) {
            co_return hex_dump(co_await pager::rpage(tx.handle, a), pager::page_size(db.pager));
        }
        if (view == "blob" && is_page) {
            co_return co_await blob_html(tx.handle, a);
        }
        if (view == "node" && is_tree && b > 0) {
            co_return db.trees[a].entry == Entry::KeyValue ? co_await node_html<HashKey>(db, tx.handle, a, b, c) : co_await node_html<VarlenKey>(db, tx.handle, a, b, c);
        }
        if (view == "row" && is_tree && c < extent && max(b, c) > 0 && db.trees[a].table != nullptr) {
            co_return co_await row_html(tx.handle, db.trees[a].table, b, c);
        }
        co_return ""_as;
    }

    void serve(Inspector& db, os::Handle listener) {
        while (true) {
            os::Socket client{os::socket_accept(listener)};
            if (!client) {
                continue;
            }
            // @note browsers open connections they may never use
            os::socket_set_timeout(client, 200);
            char             request[4096];
            os::SocketResult received = os::socket_receive(client, request, sizeof(request));
            String8          text{request, received.byte_count};
            if (!starts_with(text, "GET ")) {
                continue;
            }
            Optional<U64> end    = find(text, ' ', 4);
            AutoString8   body   = coroutine::run(respond(db, slice(text, 4, end ? *end : text.length)));
            AutoString8   status = body.length > 0 ? "200 OK"_as : "404 Not Found"_as;
            AutoString8   out    = "HTTP/1.1 "_as + status + "\r\nContent-Type: text/html; charset=utf-8\r\nConnection: close\r\nContent-Length: " + to_str(body.length) + "\r\n\r\n" + body;
            os::socket_send_all(client, out.c_str, U32(out.length));
        }
    }

    // an unlinked copy in the working directory
    os::File copy_file(os::Handle from) {
        constexpr U64    CHUNK_BYTES = 1_mb;
        os::File         to{os::file_tmp()};
        U64              length = os::file_get_stats(from).byte_count;
        DynamicArray<U8> chunk;
        resize(chunk, CHUNK_BYTES);
        for (U64 offset = 0; to && offset < length; offset += CHUNK_BYTES) {
            Rng1U64 range{.start = offset, .end = min(offset + CHUNK_BYTES, length)};
            os::file_read(from, range, chunk.ptr);
            os::file_write(to, range, chunk.ptr);
        }
        return to;
    }
}

int main(int argc, char* argv[]) {
    threads::Context main_thread_ctx{.arenas = {}, .is_main = true};
    threads::equip(&main_thread_ctx);
    os::signal_ignore_pipe();
    set_assert_handler([](const char* msg, const char* file, const char*, unsigned line) {
        debug::write_stderr("assert failed: %s at %s:%u\n", msg, file, line);
        os::process_exit(1);
    });

    auto arg_parser = argparse::create_parser("plexdb_inspect", "Shows a copy of a database as B-trees and blobs in a web browser");
    U64  path_arg   = argparse::add_positional(arg_parser, "db_path", "Path to the database file");
    U64  port_arg   = argparse::add_option(arg_parser, "--port", "-p", "TCP port to listen on, on the loopback address", "8080");
    auto args       = argparse::parse(arg_parser, argc, argv);
    if (args.help_requested || !args.ok) {
        println(args.error);
        argparse::print_help(arg_parser);
        return args.help_requested ? 0 : 1;
    }

    // @note opening replays and resets the WAL, so only copies are opened
    AutoString8            db_path{argparse::get_positional(args, path_arg)};
    os::File               db_copy{os::zero_handle()};
    DynamicArray<os::File> wal_copies;
    pager::PagerOptions    options{};
    {
        if (!os::file_exists(db_path)) {
            debug::write_stderr("error: no file \"%s\"\n", db_path.c_str);
            return 1;
        }
        os::File db_file{os::file_open(db_path, os::READ)};
        if (!db_file || !os::file_try_lock(db_file)) {
            debug::write_stderr("error: cannot open \"%s\", or a server is using it\n", db_path.c_str);
            return 1;
        }
        db_copy    = copy_file(db_file);
        options.db = db_copy;
        for (U64 i = 0; i < pager::MAX_WAL_FILE_COUNT; i++) {
            AutoString8 wal_path = db_path + ".wal" + to_str(i + 1);
            if (os::file_exists(wal_path)) {
                push_back(wal_copies, copy_file(os::File{os::file_open(wal_path, os::READ)}));
                push_back(options.wal, os::Handle(wal_copies[wal_copies.length - 1]));
            }
        }
    }

    Inspector          db;
    aio::FileIOContext io = aio::create_sync_file_io_context();
    if (!coroutine::run(open(db, io, options))) {
        debug::write_stderr("error: \"%s\" holds no database\n", db_path.c_str);
        os::process_exit(1);
    }

    U16        port = u16_from_str(argparse::get_option(args, port_arg));
    os::Socket listener{os::socket_open()};
    os::socket_set_option(listener, os::SocketOption::Reuse, true);
    if (!os::socket_bind(listener, os::IPV4_LOOPBACK, port) || !os::socket_listen(listener, 16)) {
        debug::write_stderr("error: cannot listen on port %u\n", U32(port));
        os::process_exit(1);
    }
    os::stream_write(os::stdout_stream(), "http://127.0.0.1:"_as + to_str(port) + "\n");
    serve(db, listener);
}
