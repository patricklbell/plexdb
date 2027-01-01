module;
#include <plexdb/macros/macros.h>
#if PLEXDB_OS_LINUX
#include <errno.h>
#endif

module plexdb.os.errors;

namespace plexdb::os {
#if PLEXDB_OS_LINUX
    static FileError to_file_error(S64 error) {
        switch (error) {
            case EBADF:
                return FileError::InvalidHandle;
            case EINVAL:
                return FileError::InvalidArgument;
            case EIO:
                return FileError::Device;
            case ENOSPC:
                return FileError::NoSpace;
            case EDQUOT:
                return FileError::QuotaExceeded;
            case EFBIG:
                return FileError::TooLarge;
            case EROFS:
                return FileError::ReadOnly;
            case EACCES:
            case EPERM:
                return FileError::NotPermitted;
            case ENOENT:
                return FileError::NotFound;
            case ENOMEM:
                return FileError::OutOfMemory;
            case EAGAIN:
                return FileError::WouldBlock;
            case EINTR:
                return FileError::Interrupted;
            case EOPNOTSUPP:
                return FileError::Unsupported;
            default:
                return FileError::Other;
        }
    }

    FileResult to_file_result(S64 returned) {
        if (returned < 0) {
            return FileResult{.byte_count = 0, .error = to_file_error(-returned)};
        }
        return FileResult{.byte_count = U64(returned), .error = FileError::None};
    }
#else
#error "OS library not implemented."
#endif
}
