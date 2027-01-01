module;
#include <plexdb/macros/macros.h>

#if PLEXDB_OS_LINUX
#include <signal.h>
#endif

module plexdb.os.signal_number;

namespace plexdb::os {
#if PLEXDB_OS_LINUX
    int to_signal_number(Signal signal) {
        switch (signal) {
            case Signal::Kill:
#ifdef PLEXDB_ENABLE_USER_KILL_SIGNAL
                // @note used by custom kill script
                return SIGUSR1;
#else
                return SIGTERM;
#endif
            case Signal::SegmentationFault:
                return SIGSEGV;
            case Signal::BusError:
                return SIGBUS;
            case Signal::IllegalInstruction:
                return SIGILL;
            case Signal::ArithmeticError:
                return SIGFPE;
        }
        assert_true_always(false, "not a signal");
        return 0;
    }

    Signal to_signal(int signal_number) {
        switch (signal_number) {
            case SIGSEGV:
                return Signal::SegmentationFault;
            case SIGBUS:
                return Signal::BusError;
            case SIGILL:
                return Signal::IllegalInstruction;
            case SIGFPE:
                return Signal::ArithmeticError;
            default:
                return Signal::Kill;
        }
    }
#endif
}
