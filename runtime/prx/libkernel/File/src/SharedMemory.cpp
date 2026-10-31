// Guest POSIX shared memory (shm_open) — port decision for AnyPS5
// core/libs/prx/libkernel/File/src/SharedMemory.cpp (GPL-2.0, commit 5507642).
//
// AnyPS5 backs guest shm_open with Linux memfd/`/dev/shm` objects that the guest can read(), write(),
// ftruncate() repeatedly and mmap — semantics Darwin's POSIX shm objects do not have (no read/write, one
// ftruncate). A faithful macOS backing (unlinked private files, or platform::SharedMemory plus a descriptor
// table) is open item P-15; until then shm_open and shm_unlink abort loudly with their NIDs.
//
// Because no guest shared-memory descriptor can exist, the hooks the file layer calls for every
// write/seek/truncate (File::*SharedMemory_nid_no_patch) answer exactly what AnyPS5's helpers answer for a
// descriptor that is not shared memory: -2 ("not mine, use the regular path") / false. They are correct, not
// stubs, and become real again with P-15.
#include "prx/libc/include/General.hpp"
#include "prx/libkernel/File/include/SharedMemory.hpp"

namespace File {

bool IsSharedMemoryDescriptor_nid_no_patch(int) { return false; }
std::int64_t WriteSharedMemory_nid_no_patch(int, const void*, std::size_t) { return -2; }
std::int64_t PwriteSharedMemory_nid_no_patch(int, const void*, std::size_t, std::int64_t) { return -2; }
std::int64_t SeekSharedMemory_nid_no_patch(int, std::int64_t, int) { return -2; }
int TruncateSharedMemory_nid_no_patch(int, std::int64_t) { return -2; }
std::int64_t WritevSharedMemory_nid_no_patch(int, const struct iovec*, int) { return -2; }
std::int64_t PwritevSharedMemory_nid_no_patch(int, const struct iovec*, int, std::int64_t) { return -2; }

}

extern "C" int APS5_VABI shm_open_nid_postfix(const char*, int, int) {
    NotImplemented_nid_no_patch("shm_open (QuJYZ2KVGGQ): guest POSIX shared memory needs a Darwin backing (P-15)");
}

extern "C" int APS5_VABI shm_unlink_nid_postfix(const char*) {
    NotImplemented_nid_no_patch("shm_unlink (tPWsbOUGO8k): guest POSIX shared memory needs a Darwin backing (P-15)");
}
