// Winsock 2 over Android sockets. All pointers, fd_sets and sockaddr families
// at this boundary have the 32-bit Windows layout.
#define _GNU_SOURCE
#include "recomp_runtime.h"
#include "win32_abi.h"
#include "win32_sync.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <limits.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

uint32_t win32_handle_create_file(int fd);
int win32_handle_fd(uint32_t handle);

#define SOCKET_ERROR UINT32_MAX
#define WIN_AF_INET6 23
#define WIN_FD_MAX 64
#define WSANOTINITIALISED 10093u
#define WSAEFAULT 10014u
#define WSAEINVAL 10022u
#define WSAENOTSOCK 10038u
#define WSAEMSGSIZE 10040u
#define WSAEOPNOTSUPP 10045u
#define WSAENOPROTOOPT 10042u

static atomic_uint startups;

static uint32_t socket_error(int error) {
    switch (error) {
    case 0: return 0;
    case EINTR: return 10004;
    case EACCES: case EPERM: return 10013;
    case EFAULT: return WSAEFAULT;
    case EINVAL: return WSAEINVAL;
    case EMFILE: case ENFILE: return 10024;
    case EWOULDBLOCK: case EINPROGRESS: return 10035;
    case EALREADY: return 10037;
    case EBADF: case ENOTSOCK: return WSAENOTSOCK;
    case EDESTADDRREQ: return 10039;
    case EMSGSIZE: return WSAEMSGSIZE;
    case EPROTOTYPE: return 10041;
    case ENOPROTOOPT: return WSAENOPROTOOPT;
    case EPROTONOSUPPORT: return 10043;
    case ESOCKTNOSUPPORT: return 10044;
    case EOPNOTSUPP: return WSAEOPNOTSUPP;
    case EAFNOSUPPORT: return 10047;
    case EADDRINUSE: return 10048;
    case EADDRNOTAVAIL: return 10049;
    case ENETDOWN: return 10050;
    case ENETUNREACH: return 10051;
    case ENETRESET: return 10052;
    case ECONNABORTED: return 10053;
    case ECONNRESET: case EPIPE: return 10054;
    case ENOBUFS: case ENOMEM: return 10055;
    case EISCONN: return 10056;
    case ENOTCONN: return 10057;
    case ESHUTDOWN: return 10058;
    case ETIMEDOUT: return 10060;
    case ECONNREFUSED: return 10061;
    case EHOSTUNREACH: return 10065;
    default: return WSAEINVAL;
    }
}

static void fail(Cpu *cpu, uint32_t error, unsigned argc) {
    win32_set_last_error(error);
    return_stdcall(cpu, SOCKET_ERROR, argc);
}

static void result(Cpu *cpu, ssize_t value, unsigned argc) {
    if (value < 0) fail(cpu, socket_error(errno), argc);
    else return_stdcall(cpu, (uint32_t)value, argc);
}

static int host_family(int family) {
    if (family == WIN_AF_INET6) return AF_INET6;
    if (family == 0 || family == AF_INET) return family;
    return AF_UNSPEC;
}

static uint16_t guest_family(int family) {
    return family == AF_INET6 ? WIN_AF_INET6 : (uint16_t)family;
}

static bool read_address(uint32_t address, uint32_t count, struct sockaddr_storage *storage) {
    if (!address || count < 2 || count > sizeof(*storage)) return false;
    int win_family = recomp_read16(address);
    int family = host_family(win_family);
    if ((win_family && family == AF_UNSPEC) ||
        (family == AF_INET && count < sizeof(struct sockaddr_in)) ||
        (family == AF_INET6 && count < sizeof(struct sockaddr_in6)))
        return false;
    memset(storage, 0, sizeof(*storage));
    memcpy(storage, guest_ptr(address), count);
    storage->ss_family = (sa_family_t)family;
    return true;
}

static void write_address(uint32_t address, const struct sockaddr *value, socklen_t length) {
    memcpy(guest_ptr(address), value, length);
    recomp_write16(address, guest_family(value->sa_family));
}

static bool copy_address(uint32_t address, uint32_t length_out,
                          const struct sockaddr_storage *value, socklen_t length) {
    if (!address) return true;
    if (!length_out || recomp_read32(length_out) < length) return false;
    write_address(address, (const struct sockaddr *)value, length);
    recomp_write32(length_out, length);
    return true;
}

WIN32_IMPORT(ws2_32, WSAStartup) {
    uint32_t version = ARG16(0), out = ARG32(1);
    if (!out || !(version & 0xffu)) {
        return_stdcall(cpu, out ? 10092u : WSAEFAULT, 2);
        return;
    }
    memset(guest_ptr(out), 0, 400);
    uint32_t actual = (version & 0xffu) == 1 ? (version == 1 ? 1u : 0x101u) :
                      (version == 2 || version == 0x102u) ? version : 0x202u;
    recomp_write16(out, actual);
    recomp_write16(out + 2, 0x202u);
    strcpy(guest_ptr(out + 4), "WinSock 2.2");
    strcpy(guest_ptr(out + 261), "Running");
    atomic_fetch_add(&startups, 1);
    return_stdcall(cpu, 0, 2);
}

WIN32_IMPORT(ws2_32, WSACleanup) {
    unsigned count = atomic_load(&startups);
    while (count && !atomic_compare_exchange_weak(&startups, &count, count - 1)) {}
    if (count) return_stdcall(cpu, 0, 0);
    else fail(cpu, WSANOTINITIALISED, 0);
}

WIN32_IMPORT(ws2_32, WSAGetLastError) { return_stdcall(cpu, win32_get_last_error(), 0); }
WIN32_IMPORT(ws2_32, WSASetLastError) {
    win32_set_last_error(ARG32(0));
    return_stdcall_void(cpu, 1);
}

enum { FD_READ = 1, FD_WRITE = 2, FD_OOB = 4, FD_ACCEPT = 8, FD_CONNECT = 16, FD_CLOSE = 32 };

typedef struct {
    uint32_t socket, event, mask, armed, pending;
    uint32_t connect_error;
    bool connecting;
} SocketEvent;

static pthread_mutex_t event_lock = PTHREAD_MUTEX_INITIALIZER;
static SocketEvent events[WIN_FD_MAX];
static atomic_uint event_count;

static SocketEvent *event_of(uint32_t handle) {
    for (unsigned i = 0; i < WIN_FD_MAX; ++i)
        if (events[i].socket == handle) return &events[i];
    return NULL;
}

static void rearm(uint32_t handle, uint32_t mask) {
    if (!atomic_load_explicit(&event_count, memory_order_relaxed)) return;
    pthread_mutex_lock(&event_lock);
    SocketEvent *event = event_of(handle);
    if (event) event->armed |= event->mask & mask;
    pthread_mutex_unlock(&event_lock);
    if (event) win32_notify_waiters();
}

bool win32_poll_socket_events(void) {
    if (!atomic_load_explicit(&event_count, memory_order_relaxed)) return false;
    pthread_mutex_lock(&event_lock);
    for (unsigned i = 0; i < WIN_FD_MAX; ++i) {
        SocketEvent *e = &events[i];
        if (!e->socket || !e->armed) continue;
        int fd = win32_handle_fd(e->socket);
        if (fd < 0) continue;
        struct pollfd p = { .fd = fd };
        if (e->armed & (FD_READ | FD_ACCEPT)) p.events |= POLLIN;
        if ((e->armed & FD_WRITE) || ((e->armed & FD_CONNECT) && e->connecting))
            p.events |= POLLOUT;
        if (e->armed & FD_OOB) p.events |= POLLPRI;
        if (e->armed & FD_CLOSE) p.events |= POLLRDHUP;
        if (poll(&p, 1, 0) <= 0) continue;
        uint32_t ready = 0;
        if (p.revents & POLLIN) ready |= FD_READ | FD_ACCEPT;
        if (p.revents & POLLOUT) ready |= FD_WRITE;
        if (p.revents & POLLPRI) ready |= FD_OOB;
        if (p.revents & (POLLRDHUP | POLLHUP | POLLERR)) ready |= FD_CLOSE;
        if (e->connecting && (p.revents & (POLLOUT | POLLHUP | POLLERR))) {
            int error = 0;
            socklen_t size = sizeof(error);
            if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &size) != 0) error = errno;
            e->connect_error = socket_error(error);
            ready |= FD_CONNECT;
            e->connecting = false;
        }
        ready &= e->armed;
        if (ready) {
            e->pending |= ready;
            e->armed &= ~ready;
            win32_update_event(e->event, true);
        }
    }
    pthread_mutex_unlock(&event_lock);
    return true;
}

static uint32_t socket_handle(int fd) {
    uint32_t handle = win32_handle_create_file(fd);
    if (handle == SOCKET_ERROR) {
        close(fd);
        win32_set_last_error(10024u);
    }
    return handle;
}

WIN32_IMPORT(ws2_32, socket) {
    if (!atomic_load(&startups)) { fail(cpu, WSANOTINITIALISED, 3); return; }
    int family = host_family((int)ARG32(0)), type = (int)ARG32(1), protocol = (int)ARG32(2);
    int fd = socket(family, type | SOCK_CLOEXEC, protocol);
    if (fd < 0) result(cpu, fd, 3);
    else return_stdcall(cpu, socket_handle(fd), 3);
}

static void forget_event(SocketEvent *event) {
    if (event) {
        *event = (SocketEvent){0};
        atomic_fetch_sub(&event_count, 1);
    }
}

WIN32_IMPORT(ws2_32, closesocket) {
    uint32_t handle = ARG32(0);
    pthread_mutex_lock(&event_lock);
    forget_event(event_of(handle));
    pthread_mutex_unlock(&event_lock);
    if (win32_close_handle(handle)) return_stdcall(cpu, 0, 1);
    else fail(cpu, WSAENOTSOCK, 1);
}

WIN32_IMPORT(ws2_32, shutdown) {
    result(cpu, shutdown(win32_handle_fd(ARG32(0)), (int)ARG32(1)), 2);
}

static void bind_or_connect(Cpu *cpu, bool connect_socket) {
    struct sockaddr_storage address;
    uint32_t handle = ARG32(0), length = ARG32(2);
    if (!read_address(ARG32(1), length, &address)) { fail(cpu, WSAEFAULT, 3); return; }
    int fd = win32_handle_fd(handle);
    const struct sockaddr *sa = (const struct sockaddr *)&address;
    if (!connect_socket) {
        result(cpu, bind(fd, sa, length), 3);
        return;
    }
    int rc = connect(fd, sa, length), error = rc == 0 ? 0 : errno;
    pthread_mutex_lock(&event_lock);
    SocketEvent *event = event_of(handle);
    if (event && (event->mask & FD_CONNECT)) {
        event->connecting = error == EINPROGRESS || error == EALREADY || error == EWOULDBLOCK;
        if (!event->connecting) {
            event->pending |= FD_CONNECT;
            event->armed &= ~FD_CONNECT;
            event->connect_error = socket_error(error);
            win32_update_event(event->event, true);
        }
    }
    pthread_mutex_unlock(&event_lock);
    if (rc < 0) fail(cpu, socket_error(error), 3);
    else return_stdcall(cpu, 0, 3);
}

WIN32_IMPORT(ws2_32, bind) { bind_or_connect(cpu, false); }
WIN32_IMPORT(ws2_32, connect) { bind_or_connect(cpu, true); }
WIN32_IMPORT(ws2_32, listen) {
    result(cpu, listen(win32_handle_fd(ARG32(0)), (int32_t)ARG32(1)), 2);
}

WIN32_IMPORT(ws2_32, accept) {
    uint32_t handle = ARG32(0);
    struct sockaddr_storage address;
    socklen_t length = sizeof(address);
    int fd = accept4(win32_handle_fd(handle), (struct sockaddr *)&address, &length, SOCK_CLOEXEC);
    int error = errno;
    rearm(handle, FD_ACCEPT);
    if (fd < 0) fail(cpu, socket_error(error), 3);
    else if (!copy_address(ARG32(1), ARG32(2), &address, length)) {
        close(fd);
        fail(cpu, WSAEFAULT, 3);
    } else return_stdcall(cpu, socket_handle(fd), 3);
}

static void socket_name(Cpu *cpu, bool peer) {
    struct sockaddr_storage address;
    socklen_t length = sizeof(address);
    int fd = win32_handle_fd(ARG32(0));
    int value = peer ? getpeername(fd, (struct sockaddr *)&address, &length)
                     : getsockname(fd, (struct sockaddr *)&address, &length);
    if (!value && (!ARG32(1) || !copy_address(ARG32(1), ARG32(2), &address, length)))
        fail(cpu, WSAEFAULT, 3);
    else result(cpu, value, 3);
}

WIN32_IMPORT(ws2_32, getsockname) { socket_name(cpu, false); }
WIN32_IMPORT(ws2_32, getpeername) { socket_name(cpu, true); }

static int find_option(uint32_t level, uint32_t option) {
    if (level == 0xffffu) {
        switch (option) {
        case 1: return SO_DEBUG;
        case 2: return SO_ACCEPTCONN;
        case 4: case ~4u: return SO_REUSEADDR;
        case 8: return SO_KEEPALIVE;
        case 16: return SO_DONTROUTE;
        case 32: return SO_BROADCAST;
        case 0x80: case ~0x80u: return SO_LINGER;
        case 0x100: return SO_OOBINLINE;
        case 0x1001: return SO_SNDBUF;
        case 0x1002: return SO_RCVBUF;
        case 0x1003: return SO_SNDLOWAT;
        case 0x1004: return SO_RCVLOWAT;
        case 0x1005: return SO_SNDTIMEO;
        case 0x1006: return SO_RCVTIMEO;
        case 0x1007: return SO_ERROR;
        case 0x1008: return SO_TYPE;
        default: return -1;
        }
    }
    if (level == IPPROTO_IP) {
        switch (option) {
        case 3: return IP_TOS;
        case 4: return IP_TTL;
        case 9: return IP_MULTICAST_IF;
        case 10: return IP_MULTICAST_TTL;
        case 11: return IP_MULTICAST_LOOP;
        case 12: return IP_ADD_MEMBERSHIP;
        case 13: return IP_DROP_MEMBERSHIP;
        default: return -1;
        }
    }
    if (level == IPPROTO_TCP && option == 1) return TCP_NODELAY;
    if (level == IPPROTO_IPV6) {
        switch (option) {
        case 4: return IPV6_UNICAST_HOPS;
        case 9: return IPV6_MULTICAST_IF;
        case 10: return IPV6_MULTICAST_HOPS;
        case 11: return IPV6_MULTICAST_LOOP;
        case 12: return IPV6_JOIN_GROUP;
        case 13: return IPV6_LEAVE_GROUP;
        case 27: return IPV6_V6ONLY;
        default: break;
        }
    }
    return -1;
}

static void socket_option(Cpu *cpu, bool set) {
    uint32_t level = ARG32(1), option = ARG32(2), address = ARG32(3), last = ARG32(4);
    int name = find_option(level, option), fd = win32_handle_fd(ARG32(0));
    int host_level = level == 0xffffu ? SOL_SOCKET : (int)level;
    if (name < 0) { fail(cpu, WSAENOPROTOOPT, 5); return; }
    if (!address || (!set && !last)) { fail(cpu, WSAEFAULT, 5); return; }
    socklen_t length = set ? last : recomp_read32(last);
    int rc;
    if (host_level == SOL_SOCKET && (name == SO_SNDTIMEO || name == SO_RCVTIMEO)) {
        if (length < 4) { fail(cpu, WSAEFAULT, 5); return; }
        unsigned ms = set ? recomp_read32(address) : 0;
        struct timeval time = { ms / 1000u, (suseconds_t)(ms % 1000u) * 1000 };
        socklen_t native_length = sizeof(time);
        rc = set ? setsockopt(fd, host_level, name, &time, native_length)
                 : getsockopt(fd, host_level, name, &time, &native_length);
        if (!set && rc == 0) {
            recomp_write32(address, (uint32_t)time.tv_sec * 1000u + (uint32_t)time.tv_usec / 1000u);
            recomp_write32(last, 4);
        }
    } else if (host_level == SOL_SOCKET && name == SO_LINGER) {
        unsigned guest_size = option == ~0x80u ? sizeof(uint32_t) : 2 * sizeof(uint16_t);
        if (length < guest_size) { fail(cpu, WSAEFAULT, 5); return; }
        struct linger linger = {0};
        if (set && option == ~0x80u) linger.l_onoff = !recomp_read32(address);
        else if (set) {
            linger.l_onoff = recomp_read16(address);
            linger.l_linger = recomp_read16(address + 2);
        }
        socklen_t native_length = sizeof(linger);
        rc = set ? setsockopt(fd, host_level, name, &linger, native_length)
                 : getsockopt(fd, host_level, name, &linger, &native_length);
        if (!set && rc == 0) {
            if (option == ~0x80u) recomp_write32(address, !linger.l_onoff);
            else {
                recomp_write16(address, (uint16_t)linger.l_onoff);
                recomp_write16(address + 2, (uint16_t)linger.l_linger);
            }
            recomp_write32(last, guest_size);
        }
    } else if (set && option == ~4u) {
        if (length < 4) { fail(cpu, WSAEFAULT, 5); return; }
        int reuse = !recomp_read32(address);
        rc = setsockopt(fd, host_level, name, &reuse, sizeof(reuse));
    } else {
        rc = set ? setsockopt(fd, host_level, name, guest_ptr(address), length)
                 : getsockopt(fd, host_level, name, guest_ptr(address), &length);
        if (!set && rc == 0) {
            if (host_level == SOL_SOCKET && name == SO_ERROR && length >= 4)
                recomp_write32(address, socket_error((int)recomp_read32(address)));
            if (option == ~4u && length >= 4) recomp_write32(address, !recomp_read32(address));
            recomp_write32(last, length);
        }
    }
    result(cpu, rc, 5);
}

WIN32_IMPORT(ws2_32, setsockopt) { socket_option(cpu, true); }
WIN32_IMPORT(ws2_32, getsockopt) { socket_option(cpu, false); }

static int native_flags(uint32_t win) {
    return (int)(win & 7u) | ((win & 8u) ? MSG_WAITALL : 0);
}

static void transfer(Cpu *cpu, bool send, bool addressed, bool scatter) {
    unsigned argc = scatter ? 9 : addressed ? 6 : 4;
    uint32_t handle = ARG32(0);
    int fd = win32_handle_fd(handle);
    struct iovec buffers[64];
    uint32_t count = scatter ? ARG32(2) : 1;
    uint32_t bytes_out = scatter ? ARG32(3) : 0;
    uint32_t flags = scatter ? ARG32(4) : ARG32(3);
    uint32_t addr = addressed ? ARG32(scatter ? 5 : 4) : 0;
    uint32_t addrlen = addressed ? ARG32(scatter ? 6 : 5) : 0;
    if (bytes_out) recomp_write32(bytes_out, 0);
    if (!count || count > 64 || (scatter && (!ARG32(1) || (!send && !flags)))) {
        fail(cpu, WSAEFAULT, argc);
        return;
    }
    if (scatter && (ARG32(7) || ARG32(8))) { fail(cpu, WSAEOPNOTSUPP, argc); return; }
    uint32_t buffer = ARG32(1);
    for (unsigned i = 0; i < count; ++i) {
        uint32_t length = scatter ? recomp_read32(buffer + i * 8) : ARG32(2);
        uint32_t data = scatter ? recomp_read32(buffer + i * 8 + 4) : buffer;
        if (length > INT_MAX || (length && !data)) { fail(cpu, WSAEFAULT, argc); return; }
        buffers[i] = (struct iovec){ guest_ptr(data), length };
    }
    struct sockaddr_storage address;
    if (addr && ((send && !read_address(addr, addrlen, &address)) || (!send && !addrlen))) {
        fail(cpu, WSAEFAULT, argc);
        return;
    }
    struct msghdr msg = {
        .msg_name = addr ? &address : NULL,
        .msg_namelen = addr ? (send ? addrlen : sizeof(address)) : 0,
        .msg_iov = buffers, .msg_iovlen = count,
    };
    int mode = native_flags(scatter && !send ? recomp_read32(flags) : flags);
    ssize_t size = send ? sendmsg(fd, &msg, mode | MSG_NOSIGNAL) : recvmsg(fd, &msg, mode);
    int error = errno;
    if (!send) rearm(handle, (mode & MSG_OOB) ? FD_OOB : FD_READ);
    if (send && size < 0 && error == EWOULDBLOCK) rearm(handle, FD_WRITE);
    if (size < 0) { fail(cpu, socket_error(error), argc); return; }
    if (!send && (!copy_address(addr, addrlen, &address, msg.msg_namelen) ||
                  (msg.msg_flags & MSG_TRUNC))) {
        fail(cpu, msg.msg_flags & MSG_TRUNC ? WSAEMSGSIZE : WSAEFAULT, argc);
        return;
    }
    if (bytes_out) recomp_write32(bytes_out, (uint32_t)size);
    if (scatter && !send) recomp_write32(flags, (uint32_t)msg.msg_flags & 7u);
    return_stdcall(cpu, scatter ? 0 : (uint32_t)size, argc);
}

WIN32_IMPORT(ws2_32, send) { transfer(cpu, true, false, false); }
WIN32_IMPORT(ws2_32, recv) { transfer(cpu, false, false, false); }
WIN32_IMPORT(ws2_32, sendto) { transfer(cpu, true, true, false); }
WIN32_IMPORT(ws2_32, recvfrom) { transfer(cpu, false, true, false); }
WIN32_IMPORT(ws2_32, WSASendTo) { transfer(cpu, true, true, true); }
WIN32_IMPORT(ws2_32, WSARecvFrom) { transfer(cpu, false, true, true); }

static int ioctl_socket(int fd, uint32_t code, uint32_t value) {
    if (!value) { errno = EFAULT; return -1; }
    int arg = (int)recomp_read32(value), op;
    switch (code) {
    case 0x8004667eu: op = FIONBIO; break;
    case 0x4004667fu: op = FIONREAD; break;
    case 0x40047307u: op = SIOCATMARK; break;
    default: errno = EOPNOTSUPP; return -1;
    }
    int rc = ioctl(fd, op, &arg);
    if (!rc && op != FIONBIO) recomp_write32(value, (uint32_t)arg);
    return rc;
}

WIN32_IMPORT(ws2_32, ioctlsocket) {
    result(cpu, ioctl_socket(win32_handle_fd(ARG32(0)), ARG32(1), ARG32(2)), 3);
}

WIN32_IMPORT(ws2_32, WSAIoctl) {
    uint32_t code = ARG32(1), bytes_out = ARG32(6), data = ARG32(4), size = ARG32(5);
    if (bytes_out) recomp_write32(bytes_out, 0);
    if (ARG32(7) || ARG32(8)) { fail(cpu, WSAEOPNOTSUPP, 9); return; }
    // UDP connection reset notifications are already disabled for Linux
    // unconnected datagram sockets; Winsock libraries explicitly turn them off.
    if (code == 0x9800000cu && ARG32(2) && ARG32(3) >= 4 && !recomp_read32(ARG32(2))) {
        return_stdcall(cpu, 0, 9);
        return;
    }
    if (code == 0x8004667eu) { data = ARG32(2); size = ARG32(3); }
    if (size < 4) { fail(cpu, WSAEOPNOTSUPP, 9); return; }
    int rc = ioctl_socket(win32_handle_fd(ARG32(0)), code, data);
    if (!rc && bytes_out && code != 0x8004667eu) recomp_write32(bytes_out, 4);
    result(cpu, rc, 9);
}

WIN32_IMPORT(ws2_32, __WSAFDIsSet) {
    uint32_t handle = ARG32(0), set = ARG32(1);
    uint32_t count = set ? recomp_read32(set) : 0;
    for (uint32_t i = 0; i < count && i < WIN_FD_MAX; ++i) {
        if (recomp_read32(set + 4 + i * 4) == handle) {
            return_stdcall(cpu, 1, 2);
            return;
        }
    }
    return_stdcall(cpu, 0, 2);
}

WIN32_IMPORT(ws2_32, select) {
    struct pollfd fds[3 * WIN_FD_MAX];
    uint32_t handles[3 * WIN_FD_MAX];
    uint32_t counts[3] = {0};
    const short flags[] = {POLLIN, POLLOUT, POLLPRI};
    uint32_t total = 0;
    for (unsigned group = 0; group < 3; ++group) {
        uint32_t set = ARG32(group + 1);
        if (!set) continue;
        counts[group] = recomp_read32(set);
        if (counts[group] > WIN_FD_MAX) { fail(cpu, WSAEINVAL, 5); return; }
        for (uint32_t i = 0; i < counts[group]; ++i) {
            uint32_t handle = recomp_read32(set + 4 + 4 * i);
            int fd = win32_handle_fd(handle);
            if (fd < 0) { fail(cpu, WSAENOTSOCK, 5); return; }
            fds[total] = (struct pollfd){ .fd = fd, .events = flags[group] };
            handles[total++] = handle;
        }
    }
    if (!total) { fail(cpu, WSAEINVAL, 5); return; }
    uint32_t timeout = ARG32(4);
    int ms = -1;
    if (timeout) {
        int32_t sec = (int32_t)recomp_read32(timeout), usec = (int32_t)recomp_read32(timeout + 4);
        if (sec < 0 || usec < 0 || usec >= 1000000) { fail(cpu, WSAEINVAL, 5); return; }
        uint64_t duration = (uint64_t)sec * 1000u + ((unsigned)usec + 999u) / 1000u;
        ms = duration > INT_MAX ? INT_MAX : (int)duration;
    }
    int polled = poll(fds, total, ms);
    if (polled < 0) { result(cpu, polled, 5); return; }
    uint32_t ready = 0, offset = 0;
    for (unsigned group = 0; group < 3; ++group) {
        uint32_t set = ARG32(group + 1), matched = 0;
        if (!set) continue;
        short mask = flags[group] | (group == 0 ? POLLHUP | POLLERR : group == 2 ? POLLERR : 0);
        for (uint32_t i = 0; i < counts[group]; ++i, ++offset) {
            if (fds[offset].revents & mask)
                recomp_write32(set + 4 + 4 * matched++, handles[offset]);
        }
        recomp_write32(set, matched);
        ready += matched;
    }
    return_stdcall(cpu, ready, 5);
}

WIN32_IMPORT(ws2_32, WSACreateEvent) { return_stdcall(cpu, win32_new_event(true, false), 0); }
WIN32_IMPORT(ws2_32, WSASetEvent) { return_stdcall(cpu, win32_update_event(ARG32(0), true), 1); }
WIN32_IMPORT(ws2_32, WSAResetEvent) { return_stdcall(cpu, win32_update_event(ARG32(0), false), 1); }

WIN32_IMPORT(ws2_32, WSACloseEvent) {
    uint32_t handle = ARG32(0);
    pthread_mutex_lock(&event_lock);
    for (unsigned i = 0; i < WIN_FD_MAX; ++i)
        if (events[i].event == handle) forget_event(&events[i]);
    pthread_mutex_unlock(&event_lock);
    bool closed = win32_close_handle(handle);
    if (!closed) win32_set_last_error(ERROR_INVALID_HANDLE);
    return_stdcall(cpu, closed, 1);
}

WIN32_IMPORT(ws2_32, WSAEventSelect) {
    uint32_t handle = ARG32(0), event = ARG32(1), mask = ARG32(2);
    int fd = win32_handle_fd(handle);
    if (fd < 0) { fail(cpu, WSAENOTSOCK, 3); return; }
    if (mask & ~63u || (mask && !win32_update_event(event, false))) {
        fail(cpu, WSAEINVAL, 3);
        return;
    }
    if (mask) {
        int mode = fcntl(fd, F_GETFL);
        if (mode < 0 || fcntl(fd, F_SETFL, mode | O_NONBLOCK) < 0) {
            fail(cpu, socket_error(errno), 3);
            return;
        }
    }
    pthread_mutex_lock(&event_lock);
    SocketEvent *entry = event_of(handle);
    if (!mask) forget_event(entry);
    else {
        if (!entry) {
            entry = event_of(0);
            if (entry) atomic_fetch_add(&event_count, 1);
        }
        if (entry) *entry = (SocketEvent){ .socket = handle, .event = event,
                                          .mask = mask, .armed = mask };
    }
    pthread_mutex_unlock(&event_lock);
    if (mask && !entry) fail(cpu, 10055u, 3);
    else {
        win32_notify_waiters();
        return_stdcall(cpu, 0, 3);
    }
}

WIN32_IMPORT(ws2_32, WSAEnumNetworkEvents) {
    uint32_t handle = ARG32(0), event = ARG32(1), out = ARG32(2);
    if (win32_handle_fd(handle) < 0 || !out) {
        fail(cpu, out ? WSAENOTSOCK : WSAEFAULT, 3);
        return;
    }
    win32_poll_socket_events();
    pthread_mutex_lock(&event_lock);
    SocketEvent *entry = event_of(handle);
    memset(guest_ptr(out), 0, 44);
    if (entry) {
        recomp_write32(out, entry->pending);
        if (entry->pending & FD_CONNECT) recomp_write32(out + 4 + 4 * 4, entry->connect_error);
        entry->pending = 0;
    }
    if (event) win32_update_event(event, false);
    pthread_mutex_unlock(&event_lock);
    return_stdcall(cpu, 0, 3);
}

WIN32_IMPORT(ws2_32, WSAWaitForMultipleEvents) {
    return_stdcall(cpu, win32_wait_handles(cpu, guest_ptr(ARG32(1)), ARG32(0),
                                           ARG32(2) != 0, ARG32(3), ARG32(4) != 0), 5);
}

WIN32_IMPORT(ws2_32, htons) { return_stdcall(cpu, htons(ARG16(0)), 1); }
WIN32_IMPORT(ws2_32, ntohs) { return_stdcall(cpu, ntohs(ARG16(0)), 1); }
WIN32_IMPORT(ws2_32, htonl) { return_stdcall(cpu, htonl(ARG32(0)), 1); }
WIN32_IMPORT(ws2_32, ntohl) { return_stdcall(cpu, ntohl(ARG32(0)), 1); }

WIN32_IMPORT(ws2_32, inet_addr) {
    const char *text = guest_ptr(ARG32(0));
    return_stdcall(cpu, text ? inet_addr(text) : INADDR_NONE, 1);
}

WIN32_IMPORT(ws2_32, inet_ntoa) {
    uint32_t out = cpu->fs_base + 0x4800;
    struct in_addr address = { .s_addr = ARG32(0) };
    const char *text = inet_ntop(AF_INET, &address, guest_ptr(out), INET_ADDRSTRLEN);
    return_stdcall(cpu, text ? out : 0, 1);
}

WIN32_IMPORT(ws2_32, inet_pton) {
    int family = host_family((int)ARG32(0));
    if (!family || !ARG32(1) || !ARG32(2)) { fail(cpu, family ? WSAEFAULT : 10047u, 3); return; }
    result(cpu, inet_pton(family, guest_ptr(ARG32(1)), guest_ptr(ARG32(2))), 3);
}

WIN32_IMPORT(ws2_32, inet_ntop) {
    int family = host_family((int)ARG32(0));
    uint32_t out = ARG32(2);
    const char *text = family && ARG32(1) && out
        ? inet_ntop(family, guest_ptr(ARG32(1)), guest_ptr(out), ARG32(3)) : NULL;
    if (!text) win32_set_last_error(family ? WSAEFAULT : 10047u);
    return_stdcall(cpu, text ? out : 0, 4);
}

static void local_name(char name[256]) {
    if (gethostname(name, 256) || !name[0]) strcpy(name, "BattleRealms");
    name[255] = '\0';
}

WIN32_IMPORT(ws2_32, gethostname) {
    char name[256];
    local_name(name);
    size_t length = strlen(name) + 1;
    if (!ARG32(0) || ARG32(1) < length) fail(cpu, WSAEFAULT, 2);
    else {
        memcpy(guest_ptr(ARG32(0)), name, length);
        return_stdcall(cpu, 0, 2);
    }
}

WIN32_IMPORT(ws2_32, gethostbyname) {
    const char *name = guest_ptr(ARG32(0));
    char local[256];
    local_name(local);
    if (!name) name = local;
    uint32_t ips[16], count = 0;
    if (!strcmp(name, local)) {
        struct ifaddrs *interfaces = NULL;
        if (!getifaddrs(&interfaces)) {
            for (struct ifaddrs *it = interfaces; it && count < 16; it = it->ifa_next) {
                if (it->ifa_addr && it->ifa_addr->sa_family == AF_INET &&
                    (it->ifa_flags & (IFF_UP | IFF_LOOPBACK)) == IFF_UP)
                    ips[count++] = ((const struct sockaddr_in *)it->ifa_addr)->sin_addr.s_addr;
            }
            freeifaddrs(interfaces);
        }
        if (!count) ips[count++] = htonl(INADDR_LOOPBACK);
    } else {
        struct addrinfo hints = { .ai_family = AF_INET, .ai_socktype = SOCK_DGRAM }, *list;
        if (getaddrinfo(name, NULL, &hints, &list) == 0) {
            for (struct addrinfo *it = list; it && count < 16; it = it->ai_next)
                ips[count++] = ((const struct sockaddr_in *)it->ai_addr)->sin_addr.s_addr;
            freeaddrinfo(list);
        }
    }
    if (!count) {
        win32_set_last_error(11001u);
        return_stdcall(cpu, 0, 1);
        return;
    }
    uint32_t host = cpu->fs_base + 0x4000, addresses = host + 32, values = host + 128;
    uint32_t hostname = host + 256;
    snprintf(guest_ptr(hostname), 256, "%s", name);
    recomp_write32(host, hostname);
    recomp_write32(host + 4, host + 16);
    recomp_write16(host + 8, AF_INET);
    recomp_write16(host + 10, 4);
    recomp_write32(host + 12, addresses);
    recomp_write32(host + 16, 0);
    for (uint32_t i = 0; i < count; ++i) {
        recomp_write32(addresses + i * 4, values + i * 4);
        recomp_write32(values + i * 4, ips[i]);
    }
    recomp_write32(addresses + count * 4, 0);
    return_stdcall(cpu, host, 1);
}

static void free_address_list(uint32_t entry) {
    while (entry) {
        uint32_t next = recomp_read32(entry + 28);
        guest_free(entry);
        entry = next;
    }
}

WIN32_IMPORT(ws2_32, getaddrinfo) {
    uint32_t hints_address = ARG32(2), out = ARG32(3);
    if (!out) { return_stdcall(cpu, WSAEFAULT, 4); return; }
    recomp_write32(out, 0);
    struct addrinfo hints = {0}, *list;
    if (hints_address) {
        uint32_t flags = recomp_read32(hints_address);
        if (flags & 1u) hints.ai_flags |= AI_PASSIVE;
        if (flags & 2u) hints.ai_flags |= AI_CANONNAME;
        if (flags & 4u) hints.ai_flags |= AI_NUMERICHOST;
        if (flags & 8u) hints.ai_flags |= AI_NUMERICSERV;
        if (flags & 0x100u) hints.ai_flags |= AI_ALL;
        if (flags & 0x400u) hints.ai_flags |= AI_ADDRCONFIG;
        if (flags & 0x800u) hints.ai_flags |= AI_V4MAPPED;
        hints.ai_family = host_family((int)recomp_read32(hints_address + 4));
        hints.ai_socktype = (int)recomp_read32(hints_address + 8);
        hints.ai_protocol = (int)recomp_read32(hints_address + 12);
    }
    int native = getaddrinfo(guest_ptr(ARG32(0)), guest_ptr(ARG32(1)), &hints, &list);
    if (native) {
        uint32_t error = native == EAI_AGAIN ? 11002u : native == EAI_MEMORY ? 10055u : 11001u;
        win32_set_last_error(error);
        return_stdcall(cpu, error, 4);
        return;
    }
    uint32_t link = out, error = 0;
    for (struct addrinfo *it = list; it; it = it->ai_next) {
        uint32_t name_len = it->ai_canonname ? (uint32_t)strlen(it->ai_canonname) + 1 : 0;
        uint32_t entry = guest_alloc_zeroed(32 + it->ai_addrlen + name_len);
        if (!entry) { error = 10055u; break; }
        uint32_t address = entry + 32, canon = address + it->ai_addrlen;
        uint32_t fields[] = {0, guest_family(it->ai_family), (uint32_t)it->ai_socktype,
                             (uint32_t)it->ai_protocol, it->ai_addrlen, name_len ? canon : 0,
                             address, 0};
        memcpy(recomp_ptr(entry), fields, sizeof(fields));
        write_address(address, it->ai_addr, it->ai_addrlen);
        if (name_len) memcpy(guest_ptr(canon), it->ai_canonname, name_len);
        recomp_write32(link, entry);
        link = entry + 28;
    }
    freeaddrinfo(list);
    if (error) {
        free_address_list(recomp_read32(out));
        recomp_write32(out, 0);
        win32_set_last_error(error);
    }
    return_stdcall(cpu, error, 4);
}

WIN32_IMPORT(ws2_32, freeaddrinfo) {
    free_address_list(ARG32(0));
    return_stdcall_void(cpu, 1);
}
