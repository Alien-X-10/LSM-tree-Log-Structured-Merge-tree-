#include "lsm/fault_injection.h"

#include <atomic>
#include <string>

namespace lsm {
namespace {

std::atomic<FaultInjectionCallback> g_fault_callback{nullptr};

}  // namespace

void SetFaultInjectionCallback(FaultInjectionCallback callback) noexcept {
  g_fault_callback.store(callback, std::memory_order_release);
}

FaultInjectionCallback GetFaultInjectionCallback() noexcept {
  return g_fault_callback.load(std::memory_order_acquire);
}

const char* FaultPointName(FaultPoint point) noexcept {
  switch (point) {
    case FaultPoint::kAfterSstTmpWrite:
      return "kAfterSstTmpWrite";
    case FaultPoint::kAfterSstRename:
      return "kAfterSstRename";
    case FaultPoint::kAfterManifestSync:
      return "kAfterManifestSync";
    case FaultPoint::kAfterFlushManifestCommit:
      return "kAfterFlushManifestCommit";
  }
  return "UnknownFaultPoint";
}

Status MaybeInjectFault(FaultPoint point, std::string_view context) {
  const FaultInjectionCallback cb =
      g_fault_callback.load(std::memory_order_acquire);
  if (cb == nullptr) {
    return Status::Ok();
  }
  if (!cb(point, context)) {
    return Status::Ok();
  }
  std::string msg = "injected fault at ";
  msg += FaultPointName(point);
  if (!context.empty()) {
    msg += " (";
    msg.append(context.data(), context.size());
    msg += ")";
  }
  return Status::IOError(std::move(msg));
}

}  // namespace lsm
