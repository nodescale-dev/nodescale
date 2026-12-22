// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

// OpenThread for the host tests: what the Thread services use of its API, with
// the SDK's stack mutex and assert. The names and fields are OpenThread's
// (include/openthread/), the values the test's own; the test defines the
// functions. The Makefile writes a header of each name those files include that
// includes this one.
#pragma once

#include <assert.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>

#define EFM_ASSERT(x) assert(x)

#define OPENTHREAD_FTD 1
#define OPENTHREAD_CONFIG_DEFAULT_TRANSMIT_POWER 10

typedef enum { OT_ERROR_NONE = 0, OT_ERROR_FAILED = 1, OT_ERROR_NOT_FOUND = 23 } otError;
typedef struct otInstance otInstance;
typedef struct otMessage otMessage;
typedef uint32_t otChangedFlags;
#define OT_CHANGED_NETWORK_KEY (1u << 17)

typedef enum {
  OT_DEVICE_ROLE_DISABLED,
  OT_DEVICE_ROLE_DETACHED,
  OT_DEVICE_ROLE_CHILD,
  OT_DEVICE_ROLE_ROUTER,
  OT_DEVICE_ROLE_LEADER,
} otDeviceRole;

typedef struct { uint8_t m8[8]; } otExtAddress;
typedef struct { uint8_t m8[8]; } otExtendedPanId;
typedef struct { uint8_t m8[16]; } otNetworkKey;
typedef struct { uint8_t m8[8]; } otMeshLocalPrefix;
typedef struct { char m8[17]; } otNetworkName;
typedef struct { union { uint8_t m8[16]; } mFields; } otIp6Address;

typedef struct {
  otIp6Address mPeerAddr;
  uint16_t mPeerPort;
  uint8_t mHopLimit;
} otMessageInfo;

typedef struct { otIp6Address mAddress; uint16_t mPort; } otSockAddr;
typedef struct { int unused; } otUdpSocket;
typedef void (*otUdpReceive)(void *ctx, otMessage *msg, const otMessageInfo *info);
#define OT_NETIF_THREAD_INTERNAL 1

typedef struct {
  otNetworkKey mNetworkKey;
  otNetworkName mNetworkName;
  otExtendedPanId mExtendedPanId;
  otMeshLocalPrefix mMeshLocalPrefix;
  uint16_t mPanId;
  uint16_t mChannel;
  struct {
    bool mIsNetworkKeyPresent;
    bool mIsNetworkNamePresent;
    bool mIsExtendedPanIdPresent;
    bool mIsMeshLocalPrefixPresent;
    bool mIsPanIdPresent;
    bool mIsChannelPresent;
  } mComponents;
} otOperationalDataset;

typedef struct { uint8_t mTlvs[254]; uint8_t mLength; } otOperationalDatasetTlvs;

typedef struct {
  otNetworkName mNetworkName;
  otExtendedPanId mExtendedPanId;
  uint16_t mPanId;
  uint8_t mChannel;
  int8_t mRssi;
} otActiveScanResult;
typedef void (*otHandleActiveScanResult)(otActiveScanResult *result, void *ctx);

typedef struct { bool mRxOnWhenIdle, mDeviceType, mNetworkData; } otLinkModeConfig;
typedef struct { otExtAddress mExtAddress; uint16_t mRloc16; bool mAllocated; } otRouterInfo;

typedef int16_t otNeighborInfoIterator;
#define OT_NEIGHBOR_INFO_ITERATOR_INIT 0
typedef struct {
  otExtAddress mExtAddress;
  uint32_t mAge;
  uint16_t mRloc16;
  uint8_t mLinkQualityIn;
  int8_t mAverageRssi;
  int8_t mLastRssi;
  uint8_t mLinkMargin;
  uint16_t mVersion;
  bool mRxOnWhenIdle : 1;
  bool mFullThreadDevice : 1;
  bool mFullNetworkData : 1;
  bool mIsChild : 1;
} otNeighborInfo;

typedef struct { int unused; } otCacheEntryIterator;
typedef enum { OT_CACHE_ENTRY_STATE_CACHED, OT_CACHE_ENTRY_STATE_SNOOPED } otCacheEntryState;
typedef struct { otIp6Address mTarget; uint16_t mRloc16; otCacheEntryState mState; } otCacheEntryInfo;

void sl_ot_rtos_acquire_stack_mutex(void);
void sl_ot_rtos_release_stack_mutex(void);

otInstance *otInstanceInitSingle(void);
otError otSetStateChangedCallback(otInstance *i, void (*cb)(otChangedFlags, void *), void *ctx);
bool otIp6IsEnabled(otInstance *i);
otError otIp6SetEnabled(otInstance *i, bool on);
bool otIp6IsAddressEqual(const otIp6Address *a, const otIp6Address *b);

otError otDatasetGetActive(otInstance *i, otOperationalDataset *ds);
otError otDatasetSetActive(otInstance *i, const otOperationalDataset *ds);
otError otDatasetSetActiveTlvs(otInstance *i, const otOperationalDatasetTlvs *tlvs);

uint32_t otLinkGetFrameCounter(otInstance *i);
void otLinkGetFactoryAssignedIeeeEui64(otInstance *i, otExtAddress *out);
const otExtAddress *otLinkGetExtendedAddress(otInstance *i);
void otPlatRadioSetMacFrameCounterIfLarger(otInstance *i, uint32_t counter);
int8_t otPlatRadioGetReceiveSensitivity(otInstance *i);
otError otPlatRadioSetTransmitPower(otInstance *i, int8_t dbm);
otError otPlatRadioGetTransmitPower(otInstance *i, int8_t *dbm);

otDeviceRole otThreadGetDeviceRole(otInstance *i);
otError otThreadSetEnabled(otInstance *i, bool on);
otError otThreadSetLinkMode(otInstance *i, otLinkModeConfig mode);
otError otThreadSetRouterEligible(otInstance *i, bool eligible);
otError otThreadDiscover(otInstance *i, uint32_t mask, uint16_t pan, bool joiner, bool eui_filter,
                         otHandleActiveScanResult cb, void *ctx);
bool otThreadIsDiscoverInProgress(otInstance *i);
uint8_t otThreadGetMaxRouterId(otInstance *i);
otError otThreadGetRouterInfo(otInstance *i, uint16_t id, otRouterInfo *out);
otError otThreadGetParentInfo(otInstance *i, otRouterInfo *out);
otError otThreadGetParentAverageRssi(otInstance *i, int8_t *rssi);
otError otThreadGetLeaderRloc(otInstance *i, otIp6Address *out);
uint16_t otThreadGetRloc16(otInstance *i);
otError otThreadGetNextNeighborInfo(otInstance *i, otNeighborInfoIterator *it, otNeighborInfo *out);
otError otThreadGetNextCacheEntry(otInstance *i, otCacheEntryInfo *out, otCacheEntryIterator *it);
void otThreadGetNextHopAndPathCost(otInstance *i, uint16_t dest, uint16_t *next_hop, uint8_t *cost);

otError otUdpOpen(otInstance *i, otUdpSocket *sock, otUdpReceive cb, void *ctx);
otError otUdpBind(otInstance *i, otUdpSocket *sock, const otSockAddr *name, int netif);
otError otUdpClose(otInstance *i, otUdpSocket *sock);
otError otUdpSend(otInstance *i, otUdpSocket *sock, otMessage *msg, const otMessageInfo *info);
otMessage *otUdpNewMessage(otInstance *i, const void *settings);
uint16_t otMessageGetOffset(const otMessage *m);
uint16_t otMessageGetLength(const otMessage *m);
uint16_t otMessageRead(const otMessage *m, uint16_t offset, void *buf, uint16_t len);
otError otMessageAppend(otMessage *m, const void *buf, uint16_t len);
void otMessageFree(otMessage *m);

typedef int (*otCliOutputCallback)(void *ctx, const char *format, va_list args);
void otCliInit(otInstance *i, otCliOutputCallback cb, void *ctx);
void otCliInputLine(char *line);
bool otDiagIsEnabled(otInstance *i);
