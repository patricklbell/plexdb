export module plexdb.blob.constraint;

import plexdb.base;
import plexdb.coroutine;

using namespace plexdb;

export namespace plexdb::blob {
    template<typename B>
    concept ReadableBlob = requires(B& b, U64 offset) {
        b.size_bytes;
        { rblock(b, offset) } -> SameAs<coroutine::ValueTask<TArrayView<const U8>>>;
    };

    template<typename B>
    concept Blob = ReadableBlob<B> && requires(B& b, U64 offset) {
        { rwblock(b, offset) } -> SameAs<coroutine::ValueTask<TArrayView<U8>>>;
        { remove_impl(b) } -> SameAs<coroutine::Task<void>>;
    };
}
