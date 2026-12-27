/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "TunixNetworkLink.h"

#include <iterator>
#pragma GCC visibility push(default)
#include <tunix/network_management.h>
#pragma GCC visibility pop
#include "mozilla/ScopeExit.h"
#include "mozilla/Services.h"
#include "nsHashKeys.h"
#include "nsIObserverService.h"
#include "nsINetAddr.h"
#include "nsTHashMap.h"
#include "nsThreadUtils.h"
#include "nsXULAppAPI.h"

namespace mozilla::net {
NS_IMPL_ISUPPORTS(TunixNetworkLink, nsINetworkLinkService, nsIObserver)

TunixNetworkLink::Sample TunixNetworkLink::Read() {
  int fd = tunix_network_management_open(TUNIX_NET_INSPECT);
  if (fd < 0) {
    return {};
  }
  auto closeFd = MakeScopeExit([fd]() { close(fd); });

  // A descriptor pins the selected provider, but each address family has
  // its own generation. An interrupted enumeration is never reported down.
  nsTHashMap<nsUint64HashKey, uint64_t> online;
  tunix_net_message page{};
  page.version = TUNIX_NET_VERSION;
  page.size = sizeof(page);
  page.operation = TU_NET_SNAPSHOT;
  Sample sample;
  sample.status = State::Down;
  do {
    if (tunix_network_management(fd, &page) ||
        page.count > std::size(page.records)) {
      return {};
    }
    for (unsigned i = 0; i < page.count; ++i) {
      const auto& row = page.records[i];
      if (row.kind == TU_NET_LINK && (row.flags & TUNIX_NET_UP) &&
          !(row.flags & TUNIX_NET_LOOPBACK)) {
        online.InsertOrUpdate(row.interface_id, row.attachment);
      } else if (row.kind == TU_NET_ADDRESS && row.address) {
        auto found = online.Lookup(row.interface_id);
        if (found && found.Data() == row.attachment) {
          sample.status = State::Up;
        }
      }
    }
  } while (page.cursor);
  sample.provider = page.provider;
  sample.generation4 = page.generation;

  page = {};
  page.version = TUNIX_NET_VERSION;
  page.size = sizeof(page);
  page.operation = TU_NET_IPV6;
  page.ipv6.operation = TU_NET_IPV6_SHOW;
  do {
    if (tunix_network_management(fd, &page) ||
        page.ipv6.count > std::size(page.ipv6.records)) {
      return {};
    }
    for (unsigned i = 0; i < page.ipv6.count; ++i) {
      const auto& row = page.ipv6.records[i];
      // A DAD candidate, duplicate or link-local address alone is not a
      // usable Internet connection. Preferred and deprecated are routable.
      auto state = row.flags & 0xff;
      if (row.kind != TU_NET_ADDRESS || (state != 2 && state != 3) ||
          (row.address[0] == 0xfe && (row.address[1] & 0xc0) == 0x80)) {
        continue;
      }
      auto found = online.Lookup(row.interface_id);
      if (found && found.Data() == row.attachment) {
        sample.status = State::Up;
      }
    }
  } while (page.cursor);
  sample.generation6 = page.generation;
  return sample;
}

nsresult TunixNetworkLink::Init() {
  if (!NS_IsMainThread() || !XRE_IsParentProcess()) {
    return NS_ERROR_NOT_AVAILABLE;
  }
  nsCOMPtr<nsIObserverService> observers = services::GetObserverService();
  if (!observers) {
    return NS_ERROR_NOT_AVAILABLE;
  }
  // Until network-srv supplies change subscriptions, use one coalescible
  // low-priority browser timer, never a thread or a timer per tab.
  nsresult rv = NS_NewTimerWithCallback(
      getter_AddRefs(mTimer), [self = RefPtr{this}](nsITimer*) { self->Refresh(); },
      5000, nsITimer::TYPE_REPEATING_SLACK_LOW_PRIORITY, "TunixNetworkLink"_ns);
  NS_ENSURE_SUCCESS(rv, rv);
  rv = observers->AddObserver(this, "xpcom-shutdown-threads", false);
  if (NS_FAILED(rv)) {
    mTimer->Cancel();
    mTimer = nullptr;
    return rv;
  }
  Refresh();
  return NS_OK;
}

void TunixNetworkLink::Refresh() {
  if (mPending || !mTimer) {
    return;
  }
  mPending = true;
  nsresult rv = NS_DispatchBackgroundTask(
      NS_NewRunnableFunction("TunixNetworkLink::Read", [self = RefPtr{this}] {
        auto sample = Read();
        NS_DispatchToMainThread(NS_NewRunnableFunction(
            "TunixNetworkLink::Finish", [self, sample] { self->Finish(sample); }));
      }), NS_DISPATCH_EVENT_MAY_BLOCK);
  if (NS_FAILED(rv)) {
    mPending = false;
  }
}

void TunixNetworkLink::Finish(Sample aSample) {
  mPending = false;
  if (!mTimer) {
    return;
  }
  const char* change = nullptr;
  if (mLast.status != aSample.status) {
    change = aSample.status == State::Up ? NS_NETWORK_LINK_DATA_UP
             : aSample.status == State::Down ? NS_NETWORK_LINK_DATA_DOWN
                                             : NS_NETWORK_LINK_DATA_UNKNOWN;
  } else if (aSample.status == State::Up &&
             (aSample.provider != mLast.provider ||
              aSample.generation4 != mLast.generation4 ||
              aSample.generation6 != mLast.generation6)) {
    change = NS_NETWORK_LINK_DATA_CHANGED;
  }
  mLast = aSample;
  mState = aSample.status;
  if (change) {
    if (nsCOMPtr<nsIObserverService> observers = services::GetObserverService()) {
      observers->NotifyObservers(static_cast<nsINetworkLinkService*>(this),
                                 NS_NETWORK_LINK_TOPIC,
                                 NS_ConvertASCIItoUTF16(change).get());
    }
  }
}

NS_IMETHODIMP TunixNetworkLink::Observe(nsISupports*, const char*, const char16_t*) {
  if (mTimer) {
    mTimer->Cancel();
    mTimer = nullptr;
  }
  if (nsCOMPtr<nsIObserverService> observers = services::GetObserverService()) {
    observers->RemoveObserver(this, "xpcom-shutdown-threads");
  }
  return NS_OK;
}

NS_IMETHODIMP TunixNetworkLink::GetIsLinkUp(bool* aUp) {
  *aUp = mState != State::Down;
  return NS_OK;
}
NS_IMETHODIMP TunixNetworkLink::GetLinkStatusKnown(bool* aKnown) {
  *aKnown = mState != State::Unknown;
  return NS_OK;
}
NS_IMETHODIMP TunixNetworkLink::GetLinkType(uint32_t* aType) {
  *aType = LINK_TYPE_UNKNOWN;
  return NS_OK;
}
NS_IMETHODIMP TunixNetworkLink::GetNetworkID(nsACString& aID) {
  aID.Truncate();
  return NS_OK;
}
// No global resolver list can describe a scoped network-srv policy.
// Resolution itself goes through libc and the selected network context.
NS_IMETHODIMP TunixNetworkLink::GetDnsSuffixList(nsTArray<nsCString>&) {
  return NS_ERROR_NOT_AVAILABLE;
}
NS_IMETHODIMP TunixNetworkLink::GetResolvers(nsTArray<RefPtr<nsINetAddr>>&) {
  return NS_ERROR_NOT_AVAILABLE;
}
NS_IMETHODIMP TunixNetworkLink::GetNativeResolvers(nsTArray<NetAddr>&) {
  return NS_ERROR_NOT_AVAILABLE;
}
NS_IMETHODIMP TunixNetworkLink::GetPlatformDNSIndications(uint32_t*) {
  return NS_ERROR_NOT_IMPLEMENTED;
}
}  // namespace mozilla::net
