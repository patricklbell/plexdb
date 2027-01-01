export module plexdb.os.socket;

import plexdb.base;
import plexdb.os.core;

export namespace plexdb::os {
    enum class SocketError {
        None,
        WouldBlock,
        ConnectionRefused,
        ConnectionReset,
        ConnectionClosed,
        Timeout,
        Other,
    };

    enum class SocketOption {
        NonBlocking = 0,
        NoDelay,
        Reuse,     // bind although connections of an earlier listener linger
        ReusePort, // share the port with every listener that sets this too, of any process
    };

    struct SocketResult {
        U32         byte_count;
        SocketError error;
    };

    struct IPv4Address {
        Array<U8, 4> octets; // most significant first

        bool operator==(const IPv4Address&) const = default;
    };
    inline constexpr IPv4Address IPV4_LOOPBACK{
        .octets = {127, 0, 0, 1}
    };

    Handle socket_open();
    void   socket_close(Handle socket);
    // ends both directions: pending and later sends and receives fail. Keeps the handle
    void socket_shutdown(Handle socket);
    bool socket_set_option(Handle socket, SocketOption option, bool enabled);
    bool socket_set_timeout(Handle socket, int timeout_ms);
    bool socket_connect(Handle socket, const char* host, U16 port);
    bool socket_bind(Handle socket, IPv4Address address, U16 port);
    bool socket_listen(Handle socket, int backlog);
    // the port `socket` is bound to, which the OS chose if it was bound to port 0
    U16    socket_local_port(Handle socket);
    Handle socket_accept(Handle socket);

    SocketResult socket_send(Handle socket, const void* data, U32 length);
    SocketResult socket_receive(Handle socket, void* data, U32 length);
    SocketResult socket_send_all(Handle socket, const void* data, U32 length);
    SocketResult socket_receive_all(Handle socket, void* data, U32 length);

    struct Socket {
        Handle handle = zero_handle();

        Socket() = default;
        explicit Socket(Handle h)
            : handle(h) {
        }
        ~Socket();

        Socket(const Socket&)            = delete;
        Socket& operator=(const Socket&) = delete;

        Socket(Socket&& other) noexcept;
        Socket& operator=(Socket&& other) noexcept;

        operator Handle() const {
            return handle;
        }
        explicit operator bool() const;
    };
}
