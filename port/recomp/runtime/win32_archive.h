#ifndef RECOMP_WIN32_ARCHIVE_H
#define RECOMP_WIN32_ARCHIVE_H

#include <stdint.h>
#include <sys/types.h>

typedef struct Win32Archive Win32Archive;

// An immutable, read-only packaged archive with its own file position.
Win32Archive *win32_archive_map(int fd);
void win32_archive_retain(Win32Archive *archive);
void win32_archive_release(Win32Archive *archive);
ssize_t win32_archive_read(Win32Archive *archive, void *out, uint32_t count);
int64_t win32_archive_seek(Win32Archive *archive, int64_t offset, int whence);

// A Win32 file handle owns one reference. Readers take a reference under the
// handle-table lock, so a concurrent CloseHandle cannot unmap their bytes.
uint32_t win32_handle_create_archive(int fd, Win32Archive *archive);
int win32_handle_file(uint32_t handle, Win32Archive **archive);

#endif
