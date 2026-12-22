#pragma once

#include "process.hpp"
#include <sqlite3.h>
#include <cstdlib>

namespace journal_faults {
// This single-threaded test opens only one WAL while the shim is registered.
class WalFault {
    sqlite3_vfs shim{};
    sqlite3_io_methods wal{};
    const sqlite3_io_methods* native{};
    sqlite3_vfs* original = sqlite3_vfs_find(nullptr);
    inline static WalFault* active{};

    static int write(sqlite3_file* file, const void* data, int n, sqlite3_int64 offset) {
        if (active->armed && n >= 512) {
            if (active->tear) {
                if (active->native->xWrite(file,data,n/2,offset) == SQLITE_OK) std::_Exit(crash_code);
                std::_Exit(74);
            }
            active->failed = true;
            return SQLITE_FULL;
        }
        return active->native->xWrite(file,data,n,offset);
    }
    static int open(sqlite3_vfs*, const char* path, sqlite3_file* file, int flags, int* out) {
        auto* vfs = active->original;
        int rc = vfs->xOpen(vfs,path,file,flags,out);
        if (rc == SQLITE_OK && (flags & SQLITE_OPEN_WAL)) {
            active->native = file->pMethods;
            active->wal = *file->pMethods;
            active->wal.xWrite = write;
            file->pMethods = &active->wal;
        }
        return rc;
    }
public:
    bool armed = false, tear = false, failed = false;
    WalFault() {
        if (!original || active) throw std::runtime_error("cannot intercept WAL writes");
        shim = *original;
        shim.pNext = nullptr;
        shim.zName = "vsl-journal-test";
        shim.xOpen = open;
        if (sqlite3_vfs_register(&shim, 1) != SQLITE_OK) throw std::runtime_error("cannot register test VFS");
        active = this;
    }
    WalFault(const WalFault&) = delete;
    WalFault& operator=(const WalFault&) = delete;
    ~WalFault() {
        sqlite3_vfs_unregister(&shim);
        active = nullptr;
    }
};
}
