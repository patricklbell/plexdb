export module plexdb.os.errors;

import plexdb.base;
import plexdb.os.core;

// @note for implementations within core/os, whose interfaces do not mention errno
export namespace plexdb::os {
    // `returned` is a count, or a negated errno
    FileResult to_file_result(S64 returned);
}
