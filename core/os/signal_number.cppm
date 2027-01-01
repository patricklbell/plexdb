export module plexdb.os.signal_number;

import plexdb.base;
import plexdb.os.signal;

// @note for implementations within core/os, whose interfaces do not mention signal numbers
export namespace plexdb::os {
    int    to_signal_number(Signal signal);
    Signal to_signal(int signal_number);
}
