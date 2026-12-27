/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#ifndef mozilla_net_TunixNetworkLink_h
#define mozilla_net_TunixNetworkLink_h

#include "mozilla/Atomics.h"
#include "nsCOMPtr.h"
#include "nsINetworkLinkService.h"
#include "nsIObserver.h"
#include "nsITimer.h"

namespace mozilla::net {

// The parent observes its own network-srv context. Querying a web API must
// never grant network management to a content worker or block a caller.
class TunixNetworkLink final : public nsINetworkLinkService, public nsIObserver {
 public:
  NS_DECL_THREADSAFE_ISUPPORTS
  NS_DECL_NSINETWORKLINKSERVICE
  NS_DECL_NSIOBSERVER
  nsresult Init();

 private:
  ~TunixNetworkLink() = default;
  enum class State : uint32_t { Unknown, Up, Down };
  struct Sample {
    State status = State::Unknown;
    uint64_t provider = 0;
    uint64_t generation4 = 0;
    uint64_t generation6 = 0;
  };
  static Sample Read();
  void Refresh();
  void Finish(Sample aSample);

  Atomic<State, Relaxed> mState{State::Unknown};
  // Only accessed on the main thread.
  nsCOMPtr<nsITimer> mTimer;
  Sample mLast;
  bool mPending = false;
};

}  // namespace mozilla::net
#endif
