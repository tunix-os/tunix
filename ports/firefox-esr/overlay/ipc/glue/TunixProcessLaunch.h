/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#ifndef mozilla_ipc_TunixProcessLaunch_h
#define mozilla_ipc_TunixProcessLaunch_h

#include <fcntl.h>
#include <stdio.h>
#include <unistd.h>
#pragma GCC visibility push(default)
#include <tunix/capability.h>
#include <tunix/confinement.h>
#include <tunix/jit.h>
#include <tunix/workload.h>
#pragma GCC visibility pop

#include "base/process_util.h"
#include "mozilla/UniquePtrExtensions.h"
#include "nsXULAppAPI.h"

namespace mozilla::ipc::tunix {

// Only the socket process needs the network context. Content may transfer
// handles through IPDL, but cannot open local names, reach the session bus,
// inspect the profile, or start another process. Unknown roles fail closed.
inline bool WorkerPolicy(GeckoProcessType aType, uint64_t& aAllowed) {
  aAllowed = TU_ALLOW_PATHS | TU_ALLOW_MUTATE_PATHS | TU_ALLOW_SEND_FDS |
             TU_ALLOW_RECEIVE_FDS;
  switch (aType) {
    case GeckoProcessType_Socket:
      aAllowed |= TU_ALLOW_NETWORK | TU_ALLOW_RESOLVE;
      return true;
    case GeckoProcessType_GPU:
      aAllowed |= TU_ALLOW_RENDER;
      return true;
    case GeckoProcessType_Content:
      // The cubeb backend needs playback only. It receives a private PCM
      // queue and cannot control routes, approve capture or map a device.
      aAllowed |= TU_ALLOW_PLAYBACK;
      // Elect this child only when the launcher can publish fresh code.
      // Without the grant SpiderMonkey keeps its portable interpreter.
      if (tunix_jit_available()) {
        aAllowed |= TU_ALLOW_JIT;
      }
      return true;
    case GeckoProcessType_RDD:
    case GeckoProcessType_GMPlugin:
    case GeckoProcessType_Utility:
      return true;
    default:
      return false;
  }
}

// The lists are generated from this package's link closure and runtime data.
// Keep the strings and descriptors alive until the kernel snapshots them.
// Opening each image also pins its executable lease across package upgrades.
template <typename Grant>
static bool ReadGrants(const char* aList, int aFlags,
                       std::vector<UniqueFileHandle>& aHandles,
                       std::vector<UniqueFreePtr<char>>& aPaths,
                       std::vector<Grant>& aGrants) {
  FILE* input = fopen(aList, "r");
  if (!input) {
    return false;
  }
  char* line = nullptr;
  size_t capacity = 0;
  while (getline(&line, &capacity, input) > 0) {
    line[strcspn(line, "\n")] = '\0';
    if (line[0] != '/') {
      errno = EINVAL;
      break;
    }
    int fd = open(line, aFlags | O_CLOEXEC);
    if (fd < 0) {
      fprintf(stderr, "Firefox worker source %s: %s\n", line, strerror(errno));
      break;
    }
    aHandles.emplace_back(fd);
    aPaths.emplace_back(line);
    aGrants.push_back({line, fd, 0});
    line = nullptr;
    capacity = 0;
  }
  bool ok = feof(input) && !ferror(input) && !aGrants.empty();
  int error = errno;
  free(line);
  fclose(input);
  errno = error;
  return ok;
}

inline Result<Ok, LaunchError> Launch(GeckoProcessType aType,
                                      const std::vector<std::string>& aArgs,
                                      const base::LaunchOptions& aOptions,
                                      base::ProcessHandle* aHandle) {
  static constexpr char program[] = "/usr/lib/firefox-esr/firefox";
  tunix_worker_view view{};
  auto& worker = view.base;
  if (!WorkerPolicy(aType, worker.allowed) || aArgs.empty() ||
      aOptions.full_env || aOptions.wait || !aOptions.workdir.empty()) {
    return Err(LaunchError("Tunix worker policy", EINVAL));
  }

  UniqueFileHandle executable(open(program, O_EXEC | O_CLOEXEC));
  UniqueFileHandle loader(open("/lib/ld-tunix.so", O_EXEC | O_CLOEXEC));
  UniqueFileHandle root(open("/usr/share/firefox-esr/worker-root",
                             O_RDONLY | O_DIRECTORY | O_CLOEXEC));
  if (!executable || !loader || !root) {
    return Err(LaunchError("Tunix worker root", errno));
  }
  worker.version = TU_CONFINEMENT_VERSION;
  worker.size = sizeof(view);
  worker.flags = TU_WORKER_ROOT_FD | TU_WORKER_PRIVATE_VIEW |
                 TU_WORKER_DEVICES | TU_WORKER_SCRATCH;
  worker.executable = executable.get();
  worker.interpreter = loader.get();
  worker.mounts = root.get();
  view.program = program;
  view.working_directory = "/tmp";

  std::vector<UniqueFileHandle> handles;
  std::vector<UniqueFreePtr<char>> paths;
  std::vector<tunix_worker_library> libraries;
  std::vector<tunix_worker_directory> directories;
  if (!ReadGrants("/usr/lib/firefox-esr/worker-libraries.list",
                  O_RDONLY | O_TUNIX_IMAGE_SOURCE, handles, paths, libraries) ||
      !ReadGrants("/usr/lib/firefox-esr/worker-directories.list",
                  O_RDONLY | O_DIRECTORY, handles, paths, directories)) {
    return Err(LaunchError("Tunix worker catalog", errno));
  }
  worker.libraries = libraries.data();
  worker.library_count = libraries.size();
  view.directories = directories.data();
  view.directory_count = directories.size();

  // No fork window. Only explicitly listed slots cross the boundary. Limit
  // stdio to a private sink except for opt-in diagnostics on stderr.
  bool trace = getenv("TUNIX_FIREFOX_TRACE") != nullptr;
  UniqueFileHandle sink(open("/dev/null", O_RDWR | O_CLOEXEC));
  if (!sink) {
    return Err(LaunchError("Tunix worker stdio", errno));
  }
  std::vector<tunix_worker_fd> descriptors;
  for (int slot = 0; slot < 3; ++slot) {
    int source = slot == 2 && trace ? STDERR_FILENO : int(sink.get());
    descriptors.push_back({source, slot, slot ? TU_RIGHT_WRITE : TU_RIGHT_READ});
  }
  for (auto [source, target] : aOptions.fds_to_remap) {
    uint64_t rights;
    if (tunix_fd_rights_get(source, &rights) < 0) {
      return Err(LaunchError("Tunix worker pipe", errno));
    }
    rights &= TU_RIGHT_READ | TU_RIGHT_WRITE | TU_RIGHT_STAT | TU_RIGHT_MAP_READ |
              TU_RIGHT_MAP_WRITE | TU_RIGHT_SEEK | TU_RIGHT_POLL | TU_RIGHT_SETFL |
              TU_RIGHT_SOCKET_CONTROL | TU_RIGHT_TRANSFER;
    descriptors.push_back({source, target, rights});
  }
  worker.descriptors = descriptors.data();
  worker.descriptor_count = descriptors.size();

  std::vector<char*> args;
  for (auto& arg : aArgs) {
    args.push_back(const_cast<char*>(arg.c_str()));
  }
  args.front() = const_cast<char*>(program);
  args.push_back(nullptr);
  worker.argv = args.data();

  // Start from an empty environment. Keep Gecko's explicit overrides and
  // scalar locale choices, never the parent session's secrets or search paths.
  std::vector<std::string> environment{"HOME=/tmp", "TMPDIR=/tmp",
                                        "XDG_RUNTIME_DIR=/tmp",
                                        "MOZ_HEADLESS=1"};
  // The parent owns GTK and the Wayland seat. Workers draw into Gecko's
  // existing remote surfaces and never connect to the compositor.
  for (auto key : {"LANG", "LC_ALL", "LC_TIME", "TUNIX_FIREFOX_TRACE"}) {
    if (const char* value = getenv(key)) {
      environment.emplace_back(std::string(key) + "=" + value);
    }
  }
  for (auto& [key, value] : aOptions.env_map) {
    if (key != "MOZ_HEADLESS" && !value.empty() &&
        (key.starts_with("MOZ_") || key.starts_with("MESA_"))) {
      environment.emplace_back(key + "=" + value);
    }
  }
  std::vector<char*> env;
  for (auto& entry : environment) {
    env.push_back(entry.data());
  }
  env.push_back(nullptr);
  worker.environment = env.data();

  tunix_workload_limits limits{};
  limits.version = TUNIX_WORKLOAD_VERSION;
  limits.size = sizeof(limits);
  int pid = tunix_worker_spawn_limited(&worker, &limits);
  if (pid < 0) {
    return Err(LaunchError("tunix_worker_spawn_limited", errno));
  }
  if (trace) {
    fprintf(stderr, "Firefox worker role=%s pid=%d rights=%llx files=%zu\n",
            XRE_GeckoProcessTypeToString(aType), pid,
            (unsigned long long)worker.allowed, descriptors.size());
  }
  *aHandle = pid;
  return Ok();
}

}  // namespace mozilla::ipc::tunix
#endif
