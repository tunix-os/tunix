/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

// Adapted from Mozilla's ProcInfo_bsd.cpp. Collect native observations on
// the stream transport thread already selected by ProcInfo_common.cpp.
#include "mozilla/ProcInfo.h"

#include <time.h>
#include <unistd.h>
#pragma GCC visibility push(default)
#include <tunix/process_info.h>
#pragma GCC visibility pop

namespace mozilla {

int GetCycleTimeFrequencyMHz() { return 0; }

nsresult GetCpuTimeSinceProcessStartInMs(uint64_t* aResult) {
  timespec time;
  if (clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &time)) {
    return NS_ERROR_FAILURE;
  }
  *aResult = uint64_t(time.tv_sec) * 1000 + time.tv_nsec / 1'000'000;
  return NS_OK;
}

nsresult GetCurrentProcessMemoryUsage(uint64_t* aResult) {
  // This particular API requires private physical bytes. Tunix's RSS
  // includes shared mappings, so only provide it to the resident column.
  return NS_ERROR_NOT_IMPLEMENTED;
}

nsresult GetGpuTimeSinceProcessStartInMs(uint64_t* aResult) {
  return NS_ERROR_NOT_IMPLEMENTED;
}

ProcInfoPromise::ResolveOrRejectValue GetProcInfoSync(
    nsTArray<ProcInfoRequest>&& aRequests) {
  ProcInfoPromise::ResolveOrRejectValue result;
  HashMap<base::ProcessId, ProcInfo> gathered;
  if (!gathered.reserve(aRequests.Length())) {
    result.SetReject(NS_ERROR_OUT_OF_MEMORY);
    return result;
  }
  const auto self = getpid();
  for (const auto& request : aRequests) {
    // Zero selects enumeration. Never request a machine-wide snapshot
    // here, even when the worker disappeared before its PID was read.
    if (request.pid <= 0) {
      continue;
    }
    struct tunix_process_query_v2 query{};
    query.version = TU_PROCESS_INFO_VERSION_2;
    query.bytes = sizeof(query);
    query.pid = request.pid;
    if (tunix_process_query_v2(&query) || query.count != 1) {
      continue;
    }
    const auto& row = query.records[0];
    const auto& process = row.base;
    // A stale process request must not attach site data to an unrelated
    // process. The browser launches each worker as its direct child.
    if ((process.pid != self && process.ppid != self) ||
        process.state == TU_PROCESS_ZOMBIE || process.state == TU_PROCESS_EXITING ||
        !(process.valid & TU_PROCESS_CPU_VALID)) {
      continue;
    }
    ProcInfo info;
    info.pid = process.pid;
    info.childId = request.childId;
    info.type = request.processType;
    info.origin = request.origin;
    info.windows = std::move(request.windowInfo);
    info.utilityActors = std::move(request.utilityInfo);
    info.cpuTime = row.user_ns + row.kernel_ns;
    if (process.valid & TU_PROCESS_RSS_VALID) {
      info.memory = row.resident_bytes;
    }
    if (!gathered.put(request.pid, std::move(info))) {
      result.SetReject(NS_ERROR_OUT_OF_MEMORY);
      return result;
    }
  }
  result.SetResolve(std::move(gathered));
  return result;
}

}  // namespace mozilla
