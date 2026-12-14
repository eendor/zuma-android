// File and directory imports.
//
// The guest opens its data with Windows paths such as "Levels\Levels_Multi.H2O",
// sometimes absolute with a drive letter. Those are translated to paths under
// a single installation directory supplied by the host. Case is also a real
// problem: the shipped data mixes cases and Windows does not care, while
// Android's filesystem does, so a miss falls back to a case-insensitive scan
// of the parent directory rather than failing.
#include "recomp_runtime.h"
#include "win32_abi.h"
#include "win32_archive.h"
#include "recomp_profile.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

uint32_t guest_alloc_zeroed(uint32_t size);

#define INVALID_HANDLE_VALUE 0xFFFFFFFFu
#define MAX_PATH_LEN 1024

static char g_install_dir[512] = ".";
static char g_runtime_dir[512] = "";
static char g_current_dir[MAX_PATH_LEN];
static pthread_mutex_t g_path_lock = PTHREAD_MUTEX_INITIALIZER;

void win32_set_install_dir(const char *path) {
    snprintf(g_install_dir, sizeof(g_install_dir), "%s", path);
}

const char *win32_get_install_dir(void) {
    return g_install_dir;
}

void win32_set_runtime_dir(const char *path) {
    snprintf(g_runtime_dir, sizeof(g_runtime_dir), "%s", path ? path : "");
}

const char *win32_get_runtime_dir(void) {
    return g_runtime_dir;
}

static bool is_runtime_relative(const char *relative) {
    if (!g_runtime_dir[0] || !relative || !relative[0]) return false;
    return strcasecmp(relative, "steam_api.dll") == 0 ||
           strcasecmp(relative, "steam_settings") == 0 ||
           strncasecmp(relative, "steam_settings/", 15) == 0;
}

// ---------------------------------------------------------------------------
// Path translation
// ---------------------------------------------------------------------------
// The guest never sees an Android path. Its module path, working directory and
// every absolute path it builds are rooted at this Windows folder, which maps
// onto the install directory. One root keeps the two views consistent: a path
// the guest derives from GetModuleFileName resolves to the same file as a
// relative path it opens directly.
#define GUEST_ROOT_FOLDER "Zuma"

const char *win32_guest_root(void) { return "C:\\" GUEST_ROOT_FOLDER; }

static bool separator(char c) {
    return c == '\\' || c == '/';
}

// A drive-rooted path without the installation prefix is also relative to
// the mapped install root. The game uses both forms for its resources.
static bool relative_path(const char *guest, char *out, size_t capacity) {
    bool rooted = separator(*guest);
    if (*guest && guest[1] == ':') {
        if (guest[0] != 'C' && guest[0] != 'c') return false;
        guest += 2;
        rooted = !*guest || separator(*guest);
        while (separator(*guest)) ++guest;
        size_t root = sizeof(GUEST_ROOT_FOLDER) - 1;
        if (rooted && strncasecmp(guest, GUEST_ROOT_FOLDER, root) == 0 &&
            (!guest[root] || separator(guest[root])))
            guest += root;
    }

    size_t length = 0;
    if (!rooted) {
        pthread_mutex_lock(&g_path_lock);
        length = strlen(g_current_dir);
        memcpy(out, g_current_dir, length);
        pthread_mutex_unlock(&g_path_lock);
    }
    while (*guest) {
        while (separator(*guest)) ++guest;
        const char *component = guest;
        while (*guest && !separator(*guest)) ++guest;
        size_t size = (size_t)(guest - component);
        if (!size || (size == 1 && component[0] == '.')) continue;
        if (size == 2 && component[0] == '.' && component[1] == '.') {
            while (length && out[length - 1] != '/') --length;
            if (length) --length;
            continue;
        }
        if (length + (length != 0) + size >= capacity) return false;
        if (length) out[length++] = '/';
        memcpy(out + length, component, size);
        length += size;
    }
    out[length] = 0;
    return true;
}

// Resolves one path component case-insensitively inside `dir`, appending the
// real on-disk name to `out`. Returns 0 if no match exists.
static int resolve_component(const char *dir, const char *name,
                             char *out, size_t out_size) {
    DIR *handle = opendir(dir);
    if (!handle) return 0;
    struct dirent *entry;
    int found = 0;
    while ((entry = readdir(handle)) != NULL) {
        if (strcasecmp(entry->d_name, name) == 0) {
            snprintf(out, out_size, "%s", entry->d_name);
            found = 1;
            break;
        }
    }
    closedir(handle);
    return found;
}

// Builds a host path from a guest path. Tries the direct translation first,
// because that is the common case and costs no directory reads.
static int translate_path(const char *guest, char *out, size_t out_size) {
    char relative[MAX_PATH_LEN];
    out[0] = 0;
    if (!guest || !relative_path(guest, relative, sizeof(relative))) {
        out[0] = 0;
        return 0;
    }
    const char *base_dir = is_runtime_relative(relative) ? g_runtime_dir : g_install_dir;
    if (snprintf(out, out_size, "%s/%s", base_dir, relative) >= (int)out_size) {
        out[0] = 0;
        return 0;
    }
    if (access(out, F_OK) == 0) return 1;

    // Walk the components, resolving each case-insensitively.
    char built[MAX_PATH_LEN];
    size_t used = (size_t)snprintf(built, sizeof(built), "%s", base_dir);
    char *cursor = relative;
    while (cursor && *cursor) {
        char *slash = strchr(cursor, '/');
        if (slash) *slash = '\0';

        char actual[256];
        if (!resolve_component(built, cursor, actual, sizeof(actual))) {
            // A create may target a missing leaf beneath a differently cased
            // parent. Keep the prefixes that were resolved successfully.
            if (slash) *slash = '/';
            if (snprintf(out, out_size, "%s/%s", built, cursor) >= (int)out_size)
                out[0] = 0;
            return 0;
        }
        int added = snprintf(built + used, sizeof(built) - used, "/%s", actual);
        if (added >= (int)(sizeof(built) - used)) { out[0] = 0; return 0; }
        used += (size_t)added;

        cursor = slash ? slash + 1 : NULL;
    }
    if (snprintf(out, out_size, "%s", built) >= (int)out_size) { out[0] = 0; return 0; }
    return 1;
}

// Shared entry point for other Win32 files (profile, module) so there is one
// path translator, not one per API.
int win32_translate_path(const char *guest, char *out, size_t out_size) {
    return translate_path(guest, out, out_size);
}

static int guest_path(uint32_t addr, char *out, size_t out_size) {
    return translate_path(guest_ptr(addr), out, out_size);
}

static void read_path_wide(uint32_t addr, char out[MAX_PATH_LEN]) {
    size_t length = 0;
    while (addr) {
        uint32_t code = recomp_read16(addr);
        if (!code) break;
        addr += 2;
        if (code >= 0xd800 && code <= 0xdbff) {
            uint32_t low = recomp_read16(addr);
            if (low >= 0xdc00 && low <= 0xdfff) {
                code = 0x10000 + ((code - 0xd800) << 10) + low - 0xdc00;
                addr += 2;
            }
        }
        if (code >= 0xd800 && code <= 0xdfff) code = 0xfffd;
        unsigned bytes = code < 0x80 ? 1 : code < 0x800 ? 2 : code < 0x10000 ? 3 : 4;
        if (length + bytes >= MAX_PATH_LEN) {
            out[0] = '\0';
            return;
        }
        static const uint8_t prefix[] = {0, 0, 0xc0, 0xe0, 0xf0};
        for (unsigned i = bytes; i-- > 1;) {
            out[length + i] = (char)(0x80 | (code & 0x3f));
            code >>= 6;
        }
        out[length] = (char)(prefix[bytes] | code);
        length += bytes;
    }
    out[length] = '\0';
}

static unsigned path_to_wide(uint32_t out, const char *text) {
    unsigned length = 0;
    const unsigned char *p = (const unsigned char *)text;
    while (*p) {
        uint32_t code = *p++;
        unsigned count = code < 0x80 ? 0 : code < 0xe0 ? 1 : code < 0xf0 ? 2 : 3;
        if (count) {
            code &= 0x7fu >> (count + 1);
            while (count && (*p & 0xc0) == 0x80) {
                code = code << 6 | (*p++ & 0x3f);
                --count;
            }
            if (count || code > 0x10ffff) code = 0xfffd;
        }
        if (code > 0xffff) {
            code -= 0x10000;
            if (out) recomp_write16(out + 2 * length, 0xd800 | (code >> 10));
            ++length;
            code = 0xdc00 | (code & 0x3ff);
        }
        if (out) recomp_write16(out + 2 * length, (uint16_t)code);
        ++length;
    }
    if (out) recomp_write16(out + 2 * length, 0);
    return length;
}

static int guest_path_wide(uint32_t addr, char *out, size_t out_size) {
    char narrow[MAX_PATH_LEN];
    read_path_wide(addr, narrow);
    return translate_path(*narrow ? narrow : NULL, out, out_size);
}

// ---------------------------------------------------------------------------
// Handle table (shared with win32_kernel32.c through these accessors)
// ---------------------------------------------------------------------------
uint32_t win32_handle_create_file(int fd);
int      win32_handle_fd(uint32_t handle);
void    *win32_handle_close_find(uint32_t handle);
uint32_t win32_handle_create_find(void *dir);
void    *win32_handle_find_dir(uint32_t handle);

// ---------------------------------------------------------------------------
// Opening
// ---------------------------------------------------------------------------
#define GENERIC_READ   0x80000000u
#define GENERIC_WRITE  0x40000000u

#define CREATE_NEW         1u
#define CREATE_ALWAYS      2u
#define OPEN_EXISTING      3u
#define OPEN_ALWAYS        4u
#define TRUNCATE_EXISTING  5u

static int open_flags(uint32_t access, uint32_t disposition) {
    int flags;
    if ((access & GENERIC_WRITE) && (access & GENERIC_READ)) flags = O_RDWR;
    else if (access & GENERIC_WRITE)                         flags = O_WRONLY;
    else                                                     flags = O_RDONLY;

    switch (disposition) {
        case CREATE_NEW:        flags |= O_CREAT | O_EXCL;  break;
        case CREATE_ALWAYS:     flags |= O_CREAT | O_TRUNC; break;
        case OPEN_ALWAYS:       flags |= O_CREAT;           break;
        case TRUNCATE_EXISTING: flags |= O_TRUNC;           break;
        case OPEN_EXISTING:     default:                    break;
    }
    return flags;
}

static void do_create_file(Cpu *cpu, const char *path, uint32_t access,
                            uint32_t disposition, uint32_t flags, unsigned argc) {
    recomp_boot_count(BOOT_OPEN, 1);
    int fd = open(path, open_flags(access, disposition), 0644);
    if (fd < 0) {
        win32_set_last_error(errno == ENOENT ? ERROR_FILE_NOT_FOUND
                                             : ERROR_ACCESS_DENIED);
        return_stdcall(cpu, INVALID_HANDLE_VALUE, argc);
        return;
    }
    size_t length = strlen(path);
    bool h2o = length >= 4 && strcasecmp(path + length - 4, ".H2O") == 0;
    // Only the synchronous read-only data path. Ordinary files, writable
    // handles, and mmap failures retain the kernel read/lseek behavior.
    Win32Archive *archive = h2o && access == GENERIC_READ && disposition == OPEN_EXISTING &&
                            !(flags & 0x40000000u) ? win32_archive_map(fd) : NULL;
    uint32_t handle = archive ? win32_handle_create_archive(fd, archive)
                              : win32_handle_create_file(fd);
    if (handle == INVALID_HANDLE_VALUE) {
        win32_archive_release(archive);
        close(fd);
    } else if (h2o) {
        recomp_boot_count(BOOT_H2O_OPEN, 1);
        if (archive) recomp_boot_count(BOOT_H2O_MAP, 1);
        recomp_boot_first_archive();
    }
    win32_set_last_error(handle == INVALID_HANDLE_VALUE
        ? ERROR_NOT_ENOUGH_MEMORY : ERROR_SUCCESS);
    return_stdcall(cpu, handle, argc);
}

WIN32_IMPORT(kernel32, CreateFileA) {
    char path[MAX_PATH_LEN];
    guest_path(ARG32(0), path, sizeof(path));
    do_create_file(cpu, path, ARG32(1), ARG32(4), ARG32(5), 7);
}

WIN32_IMPORT(kernel32, CreateFileW) {
    char path[MAX_PATH_LEN];
    guest_path_wide(ARG32(0), path, sizeof(path));
    do_create_file(cpu, path, ARG32(1), ARG32(4), ARG32(5), 7);
}

WIN32_IMPORT(kernel32, CreateFile2) {
    char path[MAX_PATH_LEN];
    guest_path_wide(ARG32(0), path, sizeof(path));
    uint32_t params = ARG32(4);
    // CREATEFILE2_EXTENDED_PARAMETERS::dwFileFlags
    uint32_t flags = params && recomp_read32(params) >= 12 ? recomp_read32(params + 8) : 0;
    do_create_file(cpu, path, ARG32(1), ARG32(3), flags, 5);
}

WIN32_IMPORT(kernel32, AreFileApisANSI) { return_stdcall(cpu, 1, 0); }

// ---------------------------------------------------------------------------
// Reading and writing
// ---------------------------------------------------------------------------
WIN32_IMPORT(kernel32, ReadFile) {
    uint32_t handle = ARG32(0), buffer = ARG32(1), count = ARG32(2);
    uint32_t read_out = ARG32(3);
    recomp_boot_count(BOOT_READ, 1);
    if (count && !buffer) {
        win32_set_last_error(ERROR_INVALID_PARAMETER);
        return_stdcall(cpu, 0, 5);
        return;
    }
    Win32Archive *archive;
    int fd = win32_handle_file(handle, &archive);
    if (fd < 0) {
        win32_set_last_error(ERROR_INVALID_HANDLE);
        return_stdcall(cpu, 0, 5);
        return;
    }
    ssize_t got;
    if (archive) {
        got = win32_archive_read(archive, guest_ptr(buffer), count);
        win32_archive_release(archive);
        recomp_boot_count(BOOT_H2O_READ, 1);
        recomp_boot_count(BOOT_H2O_BYTES, (uint64_t)got);
    } else {
        got = read(fd, guest_ptr(buffer), count);
    }
    if (got < 0) {
        win32_set_last_error(ERROR_ACCESS_DENIED);
        return_stdcall(cpu, 0, 5);
        return;
    }
    recomp_boot_count(BOOT_READ_BYTES, (uint64_t)got);
    if (read_out) recomp_write32(read_out, (uint32_t)got);
    return_stdcall(cpu, 1, 5);
}

// ---------------------------------------------------------------------------
// Positioning and size
// ---------------------------------------------------------------------------
#define FILE_BEGIN   0u
#define FILE_CURRENT 1u
#define FILE_END     2u

static int whence_of(uint32_t method) {
    return method == FILE_CURRENT ? SEEK_CUR
         : method == FILE_END     ? SEEK_END
         : method == FILE_BEGIN   ? SEEK_SET : -1;
}

static int64_t seek_file(uint32_t handle, int64_t offset, uint32_t method) {
    recomp_boot_count(BOOT_SEEK, 1);
    Win32Archive *archive;
    int fd = win32_handle_file(handle, &archive);
    if (fd < 0) {
        win32_set_last_error(ERROR_INVALID_HANDLE);
        return -1;
    }
    int whence = whence_of(method);
    int64_t result;
    if (archive) {
        recomp_boot_count(BOOT_H2O_SEEK, 1);
        result = win32_archive_seek(archive, offset, whence);
        win32_archive_release(archive);
    } else {
        result = whence < 0 ? -1 : lseek(fd, (off_t)offset, whence);
    }
    if (result < 0) win32_set_last_error(ERROR_INVALID_PARAMETER);
    return result;
}

WIN32_IMPORT(kernel32, SetFilePointer) {
    uint32_t handle = ARG32(0);
    int32_t low = (int32_t)ARG32(1);
    uint32_t high_ptr = ARG32(2), method = ARG32(3);
    int64_t offset = high_ptr
        ? (int64_t)(((uint64_t)recomp_read32(high_ptr) << 32) | (uint32_t)low)
        : low;

    int64_t result = seek_file(handle, offset, method);
    if (result < 0) {
        return_stdcall(cpu, INVALID_HANDLE_VALUE, 4);
        return;
    }
    if (high_ptr) recomp_write32(high_ptr, (uint32_t)((uint64_t)result >> 32));
    if ((uint32_t)result == INVALID_HANDLE_VALUE) win32_set_last_error(ERROR_SUCCESS);
    return_stdcall(cpu, (uint32_t)result, 4);
}

WIN32_IMPORT(kernel32, SetFilePointerEx) {
    uint32_t handle = ARG32(0);
    uint64_t offset = arg64(cpu, 1);
    uint32_t new_ptr = ARG32(3), method = ARG32(4);
    int64_t result = seek_file(handle, (int64_t)offset, method);
    if (result < 0) {
        return_stdcall(cpu, 0, 5);
        return;
    }
    if (new_ptr) {
        recomp_write32(new_ptr, (uint32_t)result);
        recomp_write32(new_ptr + 4, (uint32_t)((uint64_t)result >> 32));
    }
    return_stdcall(cpu, 1, 5);
}

WIN32_IMPORT(kernel32, GetFileSize) {
    uint32_t handle = ARG32(0), high_ptr = ARG32(1);
    int fd = win32_handle_fd(handle);
    struct stat st;
    if (fd < 0 || fstat(fd, &st) != 0) {
        win32_set_last_error(ERROR_INVALID_HANDLE);
        return_stdcall(cpu, INVALID_HANDLE_VALUE, 2);
        return;
    }
    if (high_ptr) recomp_write32(high_ptr, (uint32_t)((uint64_t)st.st_size >> 32));
    return_stdcall(cpu, (uint32_t)st.st_size, 2);
}

WIN32_IMPORT(kernel32, GetFileSizeEx) {
    uint32_t handle = ARG32(0), size_ptr = ARG32(1);
    int fd = win32_handle_fd(handle);
    struct stat st;
    if (fd < 0 || fstat(fd, &st) != 0) {
        win32_set_last_error(ERROR_INVALID_HANDLE);
        return_stdcall(cpu, 0, 2);
        return;
    }
    recomp_write32(size_ptr, (uint32_t)st.st_size);
    recomp_write32(size_ptr + 4, (uint32_t)((uint64_t)st.st_size >> 32));
    return_stdcall(cpu, 1, 2);
}

WIN32_IMPORT(kernel32, FlushFileBuffers) {
    int fd = win32_handle_fd(ARG32(0));
    if (fd >= 0) fsync(fd);
    return_stdcall(cpu, fd >= 0, 1);
}

WIN32_IMPORT(kernel32, SetEndOfFile) {
    int fd = win32_handle_fd(ARG32(0));
    if (fd < 0) { return_stdcall(cpu, 0, 1); return; }
    off_t here = lseek(fd, 0, SEEK_CUR);
    return_stdcall(cpu, ftruncate(fd, here) == 0, 1);
}

// ---------------------------------------------------------------------------
// Attributes
// ---------------------------------------------------------------------------
#define FILE_ATTRIBUTE_READONLY  0x001u
#define FILE_ATTRIBUTE_DIRECTORY 0x010u
#define FILE_ATTRIBUTE_NORMAL    0x080u
#define INVALID_FILE_ATTRIBUTES  0xFFFFFFFFu

static uint32_t file_attributes(const struct stat *st) {
    uint32_t attr = S_ISDIR(st->st_mode) ? FILE_ATTRIBUTE_DIRECTORY : 0;
    if (!(st->st_mode & S_IWUSR)) attr |= FILE_ATTRIBUTE_READONLY;
    return attr ? attr : FILE_ATTRIBUTE_NORMAL;
}

static uint64_t filetime(struct timespec time) {
    return 116444736000000000ull + (uint64_t)time.tv_sec * 10000000ull + time.tv_nsec / 100u;
}

static void write_file_attributes(uint32_t out, const struct stat *st) {
    uint64_t size = S_ISDIR(st->st_mode) ? 0 : (uint64_t)st->st_size;
    recomp_write32(out, file_attributes(st));
    recomp_write64(out + 4, filetime(st->st_ctim));
    recomp_write64(out + 12, filetime(st->st_atim));
    recomp_write64(out + 20, filetime(st->st_mtim));
    recomp_write32(out + 28, (uint32_t)(size >> 32));
    recomp_write32(out + 32, (uint32_t)size);
}

static void get_attributes(Cpu *cpu, bool wide, bool extended) {
    char path[MAX_PATH_LEN];
    if (wide) guest_path_wide(ARG32(0), path, sizeof(path));
    else guest_path(ARG32(0), path, sizeof(path));
    struct stat st;
    uint32_t out = extended ? ARG32(2) : 0;
    if (extended && (!out || ARG32(1))) {
        win32_set_last_error(ERROR_INVALID_PARAMETER);
        return_stdcall(cpu, 0, 3);
    } else if (stat(path, &st) != 0) {
        win32_set_last_error(ERROR_FILE_NOT_FOUND);
        return_stdcall(cpu, extended ? 0 : INVALID_FILE_ATTRIBUTES, extended ? 3 : 1);
    } else if (extended) {
        write_file_attributes(out, &st);
        return_stdcall(cpu, 1, 3);
    } else {
        return_stdcall(cpu, file_attributes(&st), 1);
    }
}

WIN32_IMPORT(kernel32, GetFileAttributesA) { get_attributes(cpu, false, false); }
WIN32_IMPORT(kernel32, GetFileAttributesW) { get_attributes(cpu, true, false); }
WIN32_IMPORT(kernel32, GetFileAttributesExW) { get_attributes(cpu, true, true); }

WIN32_IMPORT(kernel32, SetFileAttributesA) {
    return_stdcall(cpu, 1, 2);
}

WIN32_IMPORT(kernel32, GetFileTime) {
    uint32_t handle = ARG32(0);
    int fd = win32_handle_fd(handle);
    struct stat st;
    if (fd < 0 || fstat(fd, &st) != 0) { return_stdcall(cpu, 0, 4); return; }
    const struct timespec times[] = {st.st_ctim, st.st_atim, st.st_mtim};
    for (unsigned i = 1; i <= 3; ++i) {
        uint32_t out = ARG32(i);
        if (out) recomp_write64(out, filetime(times[i - 1]));
    }
    return_stdcall(cpu, 1, 4);
}

WIN32_IMPORT(kernel32, GetFileInformationByHandle) {
    struct stat st;
    uint32_t out = ARG32(1);
    if (!out || fstat(win32_handle_fd(ARG32(0)), &st) != 0) {
        win32_set_last_error(out ? ERROR_INVALID_HANDLE : ERROR_INVALID_PARAMETER);
        return_stdcall(cpu, 0, 2);
        return;
    }
    write_file_attributes(out, &st);
    memmove(recomp_ptr(out + 32), recomp_ptr(out + 28), 8);
    recomp_write32(out + 28, (uint32_t)st.st_dev);
    recomp_write32(out + 40, st.st_nlink);
    recomp_write32(out + 44, (uint32_t)((uint64_t)st.st_ino >> 32));
    recomp_write32(out + 48, (uint32_t)st.st_ino);
    return_stdcall(cpu, 1, 2);
}

WIN32_IMPORT(kernel32, GetFileInformationByHandleEx) {
    uint32_t kind = ARG32(1), out = ARG32(2), capacity = ARG32(3);
    struct stat st;
    if (!out || fstat(win32_handle_fd(ARG32(0)), &st) != 0) {
        win32_set_last_error(out ? ERROR_INVALID_HANDLE : ERROR_INVALID_PARAMETER);
        return_stdcall(cpu, 0, 4);
        return;
    }
    unsigned size = kind == 0 ? 40 : kind == 1 ? 24 : kind == 9 ? 8 : kind == 18 ? 24 : 0;
    if (!size || capacity < size) {
        win32_set_last_error(size ? ERROR_INSUFFICIENT_BUFFER : ERROR_INVALID_PARAMETER);
        return_stdcall(cpu, 0, 4);
        return;
    }
    memset(recomp_ptr(out), 0, size);
    switch (kind) {
    case 0: // FileBasicInfo
        recomp_write64(out, filetime(st.st_ctim));
        recomp_write64(out + 8, filetime(st.st_atim));
        recomp_write64(out + 16, filetime(st.st_mtim));
        recomp_write64(out + 24, filetime(st.st_ctim));
        recomp_write32(out + 32, file_attributes(&st));
        break;
    case 1: // FileStandardInfo
        recomp_write64(out, (uint64_t)st.st_blocks * 512u);
        recomp_write64(out + 8, (uint64_t)st.st_size);
        recomp_write32(out + 16, st.st_nlink);
        recomp_write8(out + 21, S_ISDIR(st.st_mode) != 0);
        break;
    case 9: // FileAttributeTagInfo
        recomp_write32(out, file_attributes(&st));
        break;
    case 18: // FileIdInfo
        recomp_write64(out, (uint64_t)st.st_dev);
        recomp_write64(out + 8, (uint64_t)st.st_ino);
        break;
    }
    return_stdcall(cpu, 1, 4);
}

static void delete_file(Cpu *cpu, bool wide) {
    char path[MAX_PATH_LEN];
    if (wide) guest_path_wide(ARG32(0), path, sizeof(path));
    else guest_path(ARG32(0), path, sizeof(path));
    int ok = unlink(path) == 0;
    if (!ok) win32_set_last_error(ERROR_FILE_NOT_FOUND);
    return_stdcall(cpu, (uint32_t)ok, 1);
}

WIN32_IMPORT(kernel32, DeleteFileA) { delete_file(cpu, false); }
WIN32_IMPORT(kernel32, DeleteFileW) { delete_file(cpu, true); }

static uint32_t file_error(int error) {
    switch (error) {
    case 0: return ERROR_SUCCESS;
    case ENOENT: return ERROR_FILE_NOT_FOUND;
    case ENOTDIR: return ERROR_PATH_NOT_FOUND;
    case EEXIST: return 80; // ERROR_FILE_EXISTS
    case ENOSPC: return 112; // ERROR_DISK_FULL
    case EXDEV: return 17; // ERROR_NOT_SAME_DEVICE
    default: return ERROR_ACCESS_DENIED;
    }
}

static uint32_t copy_file(const char *source, const char *target, bool exclusive) {
    int from = open(source, O_RDONLY | O_CLOEXEC);
    if (from < 0) return file_error(errno);
    struct stat src, dst;
    int error = 0;
    if (fstat(from, &src) != 0 || !S_ISREG(src.st_mode)) error = EACCES;
    else if (!stat(target, &dst) && src.st_dev == dst.st_dev && src.st_ino == dst.st_ino)
        error = EEXIST;
    int to = error ? -1 : open(target, O_WRONLY | O_CREAT | O_CLOEXEC |
                                      (exclusive ? O_EXCL : O_TRUNC), 0666);
    if (to < 0 && !error) error = errno;
    if (to >= 0) {
        uint8_t buffer[32768];
        for (;;) {
            ssize_t n = read(from, buffer, sizeof(buffer));
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) {
                if (n < 0) error = errno;
                break;
            }
            ssize_t sent = 0;
            while (sent < n) {
                ssize_t bytes = write(to, buffer + sent, n - sent);
                if (bytes < 0 && errno == EINTR) continue;
                if (bytes <= 0) { error = bytes < 0 ? errno : EIO; break; }
                sent += bytes;
            }
            if (error) break;
        }
        if (!error) {
            struct timespec times[] = {src.st_atim, src.st_mtim};
            futimens(to, times);
        }
        if (close(to) != 0 && !error) error = errno;
        if (error && exclusive) unlink(target);
    }
    close(from);
    return file_error(error);
}

WIN32_IMPORT(kernel32, CopyFileA) {
    char source[MAX_PATH_LEN], target[MAX_PATH_LEN];
    guest_path(ARG32(0), source, sizeof(source));
    guest_path(ARG32(1), target, sizeof(target));
    uint32_t error = copy_file(source, target, ARG32(2) != 0);
    if (error) win32_set_last_error(error);
    return_stdcall(cpu, error == 0, 3);
}

WIN32_IMPORT(kernel32, CopyFile2) {
    char source[MAX_PATH_LEN], target[MAX_PATH_LEN];
    guest_path_wide(ARG32(0), source, sizeof(source));
    guest_path_wide(ARG32(1), target, sizeof(target));
    uint32_t args = ARG32(2);
    uint32_t error;
    if (args && (recomp_read32(args) != 20 || (recomp_read32(args + 4) & ~1u) ||
                 recomp_read32(args + 8) || recomp_read32(args + 12))) {
        error = ERROR_CALL_NOT_IMPLEMENTED;
    } else error = copy_file(source, target, args && (recomp_read32(args + 4) & 1u));
    return_stdcall(cpu, error ? 0x80070000u | error : 0, 3);
}

static void move_file(Cpu *cpu, bool wide) {
    char source[MAX_PATH_LEN], target[MAX_PATH_LEN];
    uint32_t flags = ARG32(2);
    bool exists;
    if (wide) {
        guest_path_wide(ARG32(0), source, sizeof(source));
        exists = guest_path_wide(ARG32(1), target, sizeof(target));
    } else {
        guest_path(ARG32(0), source, sizeof(source));
        exists = guest_path(ARG32(1), target, sizeof(target));
    }
    uint32_t error = 0;
    if (!source[0] || !target[0] || (flags & ~0xbu)) error = ERROR_INVALID_PARAMETER;
    else if (exists && !(flags & 1) && strcmp(source, target)) error = 183;
    else if (rename(source, target) != 0) {
        if (errno == EXDEV && (flags & 2u)) {
            error = copy_file(source, target, !(flags & 1u));
            if (!error) unlink(source);
        } else error = file_error(errno);
    }
    if (!error && (flags & 8u)) {
        int fd = open(target, O_RDONLY | O_CLOEXEC);
        if (fd >= 0) {
            fsync(fd);
            close(fd);
        }
    }
    if (error) win32_set_last_error(error);
    return_stdcall(cpu, error == 0, 3);
}

WIN32_IMPORT(kernel32, MoveFileExA) { move_file(cpu, false); }
WIN32_IMPORT(kernel32, MoveFileExW) { move_file(cpu, true); }

static uint32_t directory_error(int error) {
    if (error == EEXIST) return ERROR_ALREADY_EXISTS;
    if (error == ENOENT || error == ENOTDIR) return ERROR_PATH_NOT_FOUND;
    return ERROR_ACCESS_DENIED;
}

static void create_directory(Cpu *cpu, uint32_t destination, mode_t mode, unsigned argc, bool wide) {
    char path[MAX_PATH_LEN];
    if (wide) guest_path_wide(destination, path, sizeof(path));
    else guest_path(destination, path, sizeof(path));
    int ok = mkdir(path, mode) == 0;
    if (!ok) win32_set_last_error(directory_error(errno));
    return_stdcall(cpu, ok, argc);
}

WIN32_IMPORT(kernel32, CreateDirectoryA) {
    create_directory(cpu, ARG32(0), 0755, 2, false);
}

WIN32_IMPORT(kernel32, CreateDirectoryW) {
    create_directory(cpu, ARG32(0), 0755, 2, true);
}

WIN32_IMPORT(kernel32, CreateDirectoryExA) {
    uint32_t template = ARG32(0);
    mode_t mode = 0755;
    if (template) {
        char path[MAX_PATH_LEN];
        struct stat st;
        guest_path(template, path, sizeof(path));
        if (stat(path, &st) != 0 || !S_ISDIR(st.st_mode)) {
            win32_set_last_error(ERROR_PATH_NOT_FOUND);
            return_stdcall(cpu, 0, 3);
            return;
        }
        mode = st.st_mode & 0777;
    }
    create_directory(cpu, ARG32(1), mode, 3, false);
}

static void get_current_directory(Cpu *cpu, bool wide) {
    uint32_t size = ARG32(0), buffer = ARG32(1);
    char value[MAX_PATH_LEN + sizeof("C:\\Zuma\\")];
    pthread_mutex_lock(&g_path_lock);
    snprintf(value, sizeof(value), "%s%s%s", win32_guest_root(),
             *g_current_dir ? "\\" : "", g_current_dir);
    pthread_mutex_unlock(&g_path_lock);
    for (char *p = value; *p; ++p) if (*p == '/') *p = '\\';
    uint32_t length = wide ? path_to_wide(0, value) : (uint32_t)strlen(value);
    if (!buffer || size <= length) { return_stdcall(cpu, length + 1, 2); return; }
    if (wide) path_to_wide(buffer, value);
    else memcpy(recomp_ptr(buffer), value, length + 1);
    return_stdcall(cpu, length, 2);
}

WIN32_IMPORT(kernel32, GetCurrentDirectoryA) { get_current_directory(cpu, false); }
WIN32_IMPORT(kernel32, GetCurrentDirectoryW) { get_current_directory(cpu, true); }

static void set_current_directory(Cpu *cpu, const char *guest) {
    char path[MAX_PATH_LEN];
    struct stat st;
    if (!guest || !*guest || !translate_path(guest, path, sizeof(path)) ||
        stat(path, &st) != 0 || !S_ISDIR(st.st_mode)) {
        win32_set_last_error(ERROR_PATH_NOT_FOUND);
        return_stdcall(cpu, 0, 1);
        return;
    }
    pthread_mutex_lock(&g_path_lock);
    size_t rlen = strlen(g_runtime_dir);
    size_t ilen = strlen(g_install_dir);
    const char *relative = path;
    if (rlen && strncmp(path, g_runtime_dir, rlen) == 0 && (path[rlen] == '/' || path[rlen] == '\0'))
        relative = path + rlen;
    else if (ilen && strncmp(path, g_install_dir, ilen) == 0 && (path[ilen] == '/' || path[ilen] == '\0'))
        relative = path + ilen;
    if (*relative == '/') ++relative;
    snprintf(g_current_dir, sizeof(g_current_dir), "%s", relative);
    pthread_mutex_unlock(&g_path_lock);
    return_stdcall(cpu, 1, 1);
}

WIN32_IMPORT(kernel32, SetCurrentDirectoryA) { set_current_directory(cpu, guest_ptr(ARG32(0))); }
WIN32_IMPORT(kernel32, SetCurrentDirectoryW) {
    char path[MAX_PATH_LEN];
    read_path_wide(ARG32(0), path);
    set_current_directory(cpu, path);
}

WIN32_IMPORT(kernel32, GetFullPathNameW) {
    char narrow[MAX_PATH_LEN], relative[MAX_PATH_LEN];
    char full[MAX_PATH_LEN + sizeof("C:\\Zuma\\")];
    uint32_t cap = ARG32(1), out = ARG32(2), part = ARG32(3);
    if (part) recomp_write32(part, 0);
    read_path_wide(ARG32(0), narrow);
    if (!narrow[0] || !relative_path(narrow, relative, sizeof(relative))) {
        win32_set_last_error(ERROR_INVALID_PARAMETER);
        return_stdcall(cpu, 0, 4);
        return;
    }
    snprintf(full, sizeof(full), "%s\\%s", win32_guest_root(), relative);
    for (char *p = full; *p; ++p) if (*p == '/') *p = '\\';
    unsigned length = path_to_wide(0, full);
    if (!out || cap <= length) {
        return_stdcall(cpu, length + 1, 4);
        return;
    }
    path_to_wide(out, full);
    if (part && relative[0]) {
        char *leaf = strrchr(full, '\\') + 1;
        recomp_write32(part, out + 2 * (length - path_to_wide(0, leaf)));
    }
    return_stdcall(cpu, length, 4);
}

WIN32_IMPORT(kernel32, GetDriveTypeA) {
    return_stdcall(cpu, 3u, 1);   // DRIVE_FIXED
}

WIN32_IMPORT(kernel32, GetDriveTypeW) {
    uint32_t root = ARG32(0);
    uint16_t drive = root ? recomp_read16(root) : 'C';
    return_stdcall(cpu, drive == 'C' || drive == 'c' ? 3u : 1u, 1);
}

WIN32_IMPORT(kernel32, GetLogicalDrives) {
    return_stdcall(cpu, 1u << 2, 0);   // C: only
}

WIN32_IMPORT(kernel32, GetLogicalDriveStringsA) {
    static const char drives[] = "C:\\\0";
    uint32_t size = ARG32(0), buffer = ARG32(1);
    if (size < sizeof(drives)) { return_stdcall(cpu, sizeof(drives), 2); return; }
    if (!buffer) {
        win32_set_last_error(ERROR_INVALID_PARAMETER);
        return_stdcall(cpu, 0, 2);
        return;
    }
    memcpy(guest_ptr(buffer), drives, sizeof(drives));
    return_stdcall(cpu, sizeof(drives) - 1, 2);
}

WIN32_IMPORT(kernel32, GetVolumeInformationA) {
    const char *root = guest_ptr(ARG32(0));
    if (root && strcasecmp(root, "C:\\") != 0) {
        win32_set_last_error(ERROR_PATH_NOT_FOUND);
        return_stdcall(cpu, 0, 8);
        return;
    }
    const char label[] = "Zuma", fs[] = "NTFS";
    uint32_t volume = ARG32(1), filesystem = ARG32(6);
    if ((volume && ARG32(2) < sizeof(label)) || (filesystem && ARG32(7) < sizeof(fs))) {
        win32_set_last_error(ERROR_INSUFFICIENT_BUFFER);
        return_stdcall(cpu, 0, 8);
        return;
    }
    if (volume) memcpy(guest_ptr(volume), label, sizeof(label));
    if (filesystem) memcpy(guest_ptr(filesystem), fs, sizeof(fs));
    if (ARG32(3)) recomp_write32(ARG32(3), 1);
    if (ARG32(4)) recomp_write32(ARG32(4), 255);
    if (ARG32(5)) recomp_write32(ARG32(5), 6); // case preserving, Unicode names
    return_stdcall(cpu, 1, 8);
}

// ---------------------------------------------------------------------------
// Directory enumeration
// ---------------------------------------------------------------------------
// The guest scans its folders with patterns such as "Levels\*.h2o". Windows
// matches the wildcard case-insensitively against each name, and treats "*.*"
// as "everything", including names with no dot. The directory part goes
// through the same case-insensitive translation as file opens.
typedef struct {
    DIR  *dir;
    char  path[MAX_PATH_LEN];   // host directory
    char  pattern[256];         // wildcard, already normalised
} FindState;

static int wildcard_match(const char *pattern, const char *name) {
    // Iterative glob with backtracking on the last '*'.
    const char *star = NULL, *resume = NULL;
    while (*name) {
        char p = *pattern, n = *name;
        if (p >= 'A' && p <= 'Z') p = (char)(p - 'A' + 'a');
        if (n >= 'A' && n <= 'Z') n = (char)(n - 'A' + 'a');
        if (p == '*') {
            star = pattern++;
            resume = name;
        } else if (p == '?' || p == n) {
            ++pattern;
            ++name;
        } else if (star) {
            pattern = star + 1;
            name = ++resume;
        } else {
            return 0;
        }
    }
    while (*pattern == '*') ++pattern;
    // "name." in a pattern also matches "name" with no extension on Windows.
    if (*pattern == '.' && pattern[1] == '\0') return 1;
    return *pattern == '\0';
}

// Splits a guest search path into a translated host directory and a pattern.
static int open_find(const char *guest, FindState *state) {
    char copy[MAX_PATH_LEN];
    snprintf(copy, sizeof(copy), "%s", guest);
    for (char *p = copy; *p; ++p) if (*p == '/') *p = '\\';

    char *split = strrchr(copy, '\\');
    const char *pattern = split ? split + 1 : copy;
    if (split) *split = '\0';

    snprintf(state->pattern, sizeof(state->pattern), "%s",
             strcmp(pattern, "*.*") == 0 ? "*" : pattern);

    translate_path(split == copy ? "\\" : split ? copy : ".", state->path, sizeof(state->path));
    state->dir = opendir(state->path);
    return state->dir != NULL;
}

// Advances to the next entry matching the pattern; returns 0 at the end.
static int next_match(FindState *state, char *name, size_t name_size,
                      struct stat *st) {
    struct dirent *entry;
    while ((entry = readdir(state->dir)) != NULL) {
        if (!wildcard_match(state->pattern, entry->d_name)) continue;
        char full[MAX_PATH_LEN * 2];
        snprintf(full, sizeof(full), "%s/%s", state->path, entry->d_name);
        if (stat(full, st) != 0) continue;
        snprintf(name, name_size, "%s", entry->d_name);
        return 1;
    }
    return 0;
}

// The fields both WIN32_FIND_DATA variants share: 44 bytes of attributes,
// times and size, followed by the names.
static void write_find_header(uint32_t data, const struct stat *st) {
    write_file_attributes(data, st);
    recomp_write32(data + 36, 0);
    recomp_write32(data + 40, 0);
}

// WIN32_FIND_DATAA: header, cFileName[260], cAlternateFileName[14].
static void write_find_data_a(uint32_t data, const char *name, const struct stat *st) {
    write_find_header(data, st);
    memset(recomp_ptr(data + 44), 0, 260 + 14);
    snprintf((char *)recomp_ptr(data + 44), 260, "%s", name);
}

// WIN32_FIND_DATAW: header, cFileName[260] and cAlternateFileName[14] in UTF-16.
static void write_find_data_w(uint32_t data, const char *name, const struct stat *st) {
    write_find_header(data, st);
    memset(recomp_ptr(data + 44), 0, (260 + 14) * 2);
    path_to_wide(data + 44, name);
}

static void find_first(Cpu *cpu, const char *guest, uint32_t data, int wide,
                       unsigned argc) {
    FindState *state = calloc(1, sizeof(*state));
    char name[256];
    struct stat st;
    if (!state || !open_find(guest, state) ||
        !next_match(state, name, sizeof(name), &st)) {
        if (state && state->dir) closedir(state->dir);
        free(state);
        win32_set_last_error(ERROR_FILE_NOT_FOUND);
        return_stdcall(cpu, INVALID_HANDLE_VALUE, argc);
        return;
    }
    if (wide) write_find_data_w(data, name, &st);
    else      write_find_data_a(data, name, &st);

    uint32_t handle = win32_handle_create_find(state);
    if (handle == INVALID_HANDLE_VALUE) {
        closedir(state->dir);
        free(state);
    }
    win32_set_last_error(handle == INVALID_HANDLE_VALUE
        ? ERROR_NOT_ENOUGH_MEMORY : ERROR_SUCCESS);
    return_stdcall(cpu, handle, argc);
}

static void find_next(Cpu *cpu, uint32_t handle, uint32_t data, int wide) {
    FindState *state = win32_handle_find_dir(handle);
    char name[256];
    struct stat st;
    if (!state) {
        win32_set_last_error(ERROR_INVALID_HANDLE);
        return_stdcall(cpu, 0, 2);
        return;
    }
    if (!next_match(state, name, sizeof(name), &st)) {
        win32_set_last_error(ERROR_NO_MORE_FILES);
        return_stdcall(cpu, 0, 2);
        return;
    }
    if (wide) write_find_data_w(data, name, &st);
    else      write_find_data_a(data, name, &st);
    return_stdcall(cpu, 1, 2);
}

WIN32_IMPORT(kernel32, FindFirstFileA) {
    uint32_t pattern = ARG32(0), data = ARG32(1);
    find_first(cpu, pattern ? (const char *)recomp_ptr(pattern) : "", data, 0, 2);
}

WIN32_IMPORT(kernel32, FindFirstFileW) {
    char narrow[MAX_PATH_LEN];
    read_path_wide(ARG32(0), narrow);
    find_first(cpu, narrow, ARG32(1), 1, 2);
}

// (lpFileName, fInfoLevelId, lpFindFileData, fSearchOp, lpSearchFilter, flags)
WIN32_IMPORT(kernel32, FindFirstFileExW) {
    char narrow[MAX_PATH_LEN];
    read_path_wide(ARG32(0), narrow);
    find_first(cpu, narrow, ARG32(2), 1, 6);
}

WIN32_IMPORT(kernel32, FindNextFileA) {
    find_next(cpu, ARG32(0), ARG32(1), 0);
}

WIN32_IMPORT(kernel32, FindNextFileW) {
    find_next(cpu, ARG32(0), ARG32(1), 1);
}

WIN32_IMPORT(kernel32, FindClose) {
    uint32_t handle = ARG32(0);
    FindState *state = win32_handle_close_find(handle);
    if (!state) {
        win32_set_last_error(ERROR_INVALID_HANDLE);
        return_stdcall(cpu, 0, 1);
        return;
    }
    closedir(state->dir);
    free(state);
    return_stdcall(cpu, 1, 1);
}
