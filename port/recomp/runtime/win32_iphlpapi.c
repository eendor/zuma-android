// The guest reads 32-bit IP_ADAPTER_ADDRESSES and nested SOCKET_ADDRESS
// lists. Marshal the Android addresses without carrying any host pointers.
#include "recomp_runtime.h"
#include "win32_abi.h"

#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

enum {
    WIN_AF_INET6 = 23,
    ADAPTER_SIZE = 376,
    UNICAST_SIZE = 48,
    PREFIX_SIZE = 24,
    ADDRESS_SIZE = 32,
    NAME_SIZE = (IF_NAMESIZE * 3 + 7) & ~7,
    SKIP_UNICAST = 1,
    INCLUDE_PREFIX = 0x10,
};

static bool ip_address(const struct ifaddrs *address, int family) {
    if (!address->ifa_addr) return false;
    int actual = address->ifa_addr->sa_family;
    return (actual == AF_INET || actual == AF_INET6) && (!family || actual == family);
}

static bool first_address(const struct ifaddrs *list, const struct ifaddrs *item, int family) {
    if (!ip_address(item, family)) return false;
    for (; list != item; list = list->ifa_next)
        if (ip_address(list, family) && !strcmp(list->ifa_name, item->ifa_name)) return false;
    return true;
}

static unsigned prefix_length(const struct ifaddrs *item) {
    const struct sockaddr *mask = item->ifa_netmask;
    if (!mask) return 0;
    unsigned bits = 0;
    if (mask->sa_family == AF_INET)
        return __builtin_popcount(((const struct sockaddr_in *)mask)->sin_addr.s_addr);
    const struct sockaddr_in6 *v6 = (const struct sockaddr_in6 *)mask;
    for (unsigned i = 0; i < 16; ++i) bits += __builtin_popcount(v6->sin6_addr.s6_addr[i]);
    return bits;
}

static void adapter_address(uint32_t node, uint32_t data, const struct ifaddrs *item, bool prefix) {
    bool v6 = item->ifa_addr->sa_family == AF_INET6;
    uint32_t count = v6 ? sizeof(struct sockaddr_in6) : sizeof(struct sockaddr_in);
    memcpy(recomp_ptr(data), item->ifa_addr, count);
    if (v6) recomp_write16(data, WIN_AF_INET6);
    if (prefix && item->ifa_netmask) {
        // Form the network address by masking just the address bytes. Keep
        // the IPv6 scope ID so link-local routes retain their interface.
        unsigned start = v6 ? 8 : 4;
        const uint8_t *mask = (const uint8_t *)item->ifa_netmask;
        for (unsigned i = start; i < start + (v6 ? 16u : 4u); ++i)
            recomp_write8(data + i, recomp_read8(data + i) & mask[i]);
    }
    recomp_write32(node + 12, data);
    recomp_write32(node + 16, count);
}

WIN32_IMPORT(iphlpapi, if_nametoindex) {
    const char *name = guest_ptr(ARG32(0));
    uint32_t index = name ? if_nametoindex(name) : 0;
    if (!index) win32_set_last_error(name ? 1168u : ERROR_INVALID_PARAMETER);
    return_stdcall(cpu, index, 1);
}

WIN32_IMPORT(iphlpapi, GetAdaptersAddresses) {
    uint32_t family = ARG32(0), flags = ARG32(1), out = ARG32(3), size = ARG32(4);
    if (!size || ARG32(2) || (family && family != AF_INET && family != WIN_AF_INET6)) {
        return_stdcall(cpu, ERROR_INVALID_PARAMETER, 5);
        return;
    }
    int host_family = family == WIN_AF_INET6 ? AF_INET6 : (int)family;
    struct ifaddrs *interfaces;
    if (getifaddrs(&interfaces) != 0) {
        return_stdcall(cpu, ERROR_NO_MORE_FILES, 5);
        return;
    }

    bool unicast = !(flags & SKIP_UNICAST), prefixes = flags & INCLUDE_PREFIX;
    unsigned record_size = (unicast ? UNICAST_SIZE + ADDRESS_SIZE : 0) +
                           (prefixes ? PREFIX_SIZE + ADDRESS_SIZE : 0);
    uint32_t needed = 0;
    for (const struct ifaddrs *a = interfaces; a; a = a->ifa_next) {
        if (!ip_address(a, host_family)) continue;
        needed += record_size;
        if (first_address(interfaces, a, host_family)) needed += ADAPTER_SIZE + NAME_SIZE;
    }
    uint32_t capacity = recomp_read32(size);
    recomp_write32(size, needed);
    if (!needed || !out || capacity < needed) {
        freeifaddrs(interfaces);
        return_stdcall(cpu, needed ? 111u : 232u, 5); // ERROR_BUFFER_OVERFLOW / ERROR_NO_DATA
        return;
    }

    memset(recomp_ptr(out), 0, needed);
    int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    uint32_t next_adapter = 0;
    for (const struct ifaddrs *a = interfaces; a; a = a->ifa_next) {
        if (!first_address(interfaces, a, host_family)) continue;
        uint32_t adapter = out, name = adapter + ADAPTER_SIZE, wide = name + IF_NAMESIZE;
        if (next_adapter) recomp_write32(next_adapter, adapter);
        next_adapter = adapter + 8;
        out += ADAPTER_SIZE + NAME_SIZE;

        unsigned index = if_nametoindex(a->ifa_name);
        recomp_write32(adapter, ADAPTER_SIZE);
        recomp_write32(adapter + 4, index);
        recomp_write32(adapter + 12, name);
        recomp_write32(adapter + 32, wide + 2 * (IF_NAMESIZE - 1)); // Empty DNS suffix.
        recomp_write32(adapter + 36, wide);
        recomp_write32(adapter + 40, wide);
        size_t length = strnlen(a->ifa_name, IF_NAMESIZE - 1);
        memcpy(recomp_ptr(name), a->ifa_name, length);
        for (size_t i = 0; i < length; ++i) recomp_write16(wide + 2 * i, (uint8_t)a->ifa_name[i]);
        uint32_t type = (a->ifa_flags & IFF_LOOPBACK) ? 24 :
                        !strncmp(a->ifa_name, "wlan", 4) ? 71 : 6;
        uint32_t adapter_flags = (a->ifa_flags & IFF_MULTICAST) ? 0 : 0x10;
        recomp_write32(adapter + 64, type);
        recomp_write32(adapter + 68, (a->ifa_flags & IFF_UP) ? 1 : 2);
        if (fd >= 0) {
            struct ifreq req = {0};
            memcpy(req.ifr_name, a->ifa_name, length);
            if (ioctl(fd, SIOCGIFMTU, &req) == 0) recomp_write32(adapter + 60, req.ifr_mtu);
        }

        uint32_t next_unicast = adapter + 16, next_prefix = adapter + 140;
        for (const struct ifaddrs *b = a; b; b = b->ifa_next) {
            if (!ip_address(b, host_family) || strcmp(a->ifa_name, b->ifa_name)) continue;
            if (b->ifa_addr->sa_family == AF_INET6) {
                adapter_flags |= 0x100;
                recomp_write32(adapter + 72, index);
                recomp_write32(adapter + 84, index); // ZoneIndices[ScopeLevelLink]
            } else adapter_flags |= 0x80;
            unsigned bits = prefix_length(b);
            if (unicast) {
                recomp_write32(next_unicast, out);
                next_unicast = out + 8;
                recomp_write32(out, UNICAST_SIZE);
                recomp_write32(out + 28, 4); // IpDadStatePreferred
                recomp_write32(out + 32, UINT32_MAX);
                recomp_write32(out + 36, UINT32_MAX);
                recomp_write32(out + 40, UINT32_MAX);
                recomp_write8(out + 44, bits);
                adapter_address(out, out + UNICAST_SIZE, b, false);
                out += UNICAST_SIZE + ADDRESS_SIZE;
            }
            if (prefixes) {
                recomp_write32(next_prefix, out);
                next_prefix = out + 8;
                recomp_write32(out, PREFIX_SIZE);
                recomp_write32(out + 20, bits);
                adapter_address(out, out + PREFIX_SIZE, b, true);
                out += PREFIX_SIZE + ADDRESS_SIZE;
            }
        }
        recomp_write32(adapter + 56, adapter_flags);
    }
    if (fd >= 0) close(fd);
    freeifaddrs(interfaces);
    return_stdcall(cpu, 0, 5);
}
