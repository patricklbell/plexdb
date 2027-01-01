export module plexdb.test.os_faults;

import plexdb.base;
import plexdb.os;

using namespace plexdb;

// makes the real system fail
export {
    // caps file growth of this process while alive
    struct FileSizeLimit {
        U64 previous = 0;

        explicit FileSizeLimit(U64 byte_count);
        FileSizeLimit(const FileSizeLimit&)            = delete;
        FileSizeLimit& operator=(const FileSizeLimit&) = delete;
        ~FileSizeLimit();
    };

    // what `body` returns in a copy of this process, or the first assert that fails and stops it
    // @note what it leaves running ends with the copy
    // @precondition no other thread runs
    AutoString8 in_child_process(const AutoFunctor<AutoString8()>& body);

    enum class SystemCall {
        FileSync,
        AioSubmit,
    };

    // the kernel refuses it to the calling thread, for the rest of the thread's life
    // @note false if it cannot
    bool refuse(SystemCall call, os::FileError error);
}
