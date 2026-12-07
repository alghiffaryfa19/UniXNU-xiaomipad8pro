// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <IOKit/IOLib.h>
#include <libkern/libkern.h>
#include <sys/errno.h>
#include <sys/sysctl.h>
#include "StartupDiskEsp.h"

extern "C" int native_ufs_part_read(uint32_t lun, uint64_t lba, uint32_t blocks, void *dst);

SYSCTL_DECL(_machdep);

namespace {

uint64_t espFirst, espBlocks;
struct sysctl_oid espOid;

// A request with a path returns a one-byte presence flag. A plain read returns
// only the UniXNU menu config. Both operations read the ESP.
int probeEsp(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
  char path[1024];
  const bool stat = req->newptr != 0;
  if (stat) {
    if (req->newlen < 2 || req->newlen > sizeof path) return EINVAL;
    const int error = SYSCTL_IN(req, path, req->newlen);
    if (error) return error;
    if (strnlen(path, req->newlen) != req->newlen - 1 || !StartupDiskEsp::validPath(path)) return EINVAL;
  }

  auto *esp = IOMallocType(StartupDiskEsp);
  if (!esp) return ENOMEM;
  FatFile file;
  int result = 0;
  int status = esp->mount(espFirst, espBlocks, native_ufs_part_read);
  if (status == FatOk) status = esp->open(stat ? path : StartupDiskEsp::configPath, !stat, &file);
  if (!stat && status == FatRange) {
    result = EFBIG;
  } else if (status != FatOk && status != FatNotFound && status != FatNotDirectory) {
    result = EIO;
  } else {
    const uint8_t present = status == FatOk && !file.directory && file.size != 0;
    if (stat) {
      result = SYSCTL_OUT(req, &present, sizeof present);
    } else if (present && !req->oldptr) {
      result = SYSCTL_OUT(req, nullptr, file.size);
    } else if (present) {
      void *config = IOMallocData(file.size);
      if (!config) {
        result = ENOMEM;
      } else {
        result = esp->readConfig(file, config) == FatOk
                 ? SYSCTL_OUT(req, config, file.size) : EIO;
        IOFreeData(config, file.size);
      }
    }
  }
  IOFreeType(esp, StartupDiskEsp);
  return result;
}

} // namespace

void nativeUfsRegisterEsp(uint64_t first, uint64_t blocks)
{
  if (espBlocks || !StartupDiskEsp::validRange(first, blocks)) return;
  espFirst = first;
  espBlocks = blocks;
  espOid.oid_parent = &sysctl__machdep_children;
  espOid.oid_number = OID_AUTO;
  espOid.oid_kind = static_cast<int>(CTLTYPE_OPAQUE | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED | CTLFLAG_OID2);
  espOid.oid_name = "piano_startup_esp";
  espOid.oid_handler = probeEsp;
  espOid.oid_fmt = "S,piano_startup_esp";
  espOid.oid_version = SYSCTL_OID_VERSION;
  sysctl_register_oid(&espOid);
}

void nativeUfsUnregisterEsp()
{
  if (!espBlocks) return;
  sysctl_unregister_oid(&espOid);
  espBlocks = 0;
}
