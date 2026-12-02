// The part of the Meta Platform SDK's C API that host/platform/meta_platform.cpp calls, declared here so the host
// needs neither the SDK's headers nor a link-time dependency. The library is libovrplatformloader.so from Meta's
// Android Platform SDK on Maven Central (com.meta.horizon.platform.ovr:android-platform-sdk, fetched by
// tools/setup.sh; the same loader the C SDK download ships). tools/pack.mjs puts it into an APK whose host.json sets
// app.metaAppId; ovr::load() opens it at run time and resolves every function below, or none.
//
// Handles are opaque; the enums are the SDK's, in its order. A function pointer stands in for each function under
// the SDK's own name, so the call sites read as they would against OVR_Platform.h.
#pragma once
#include <cstddef>
#include <cstdint>
#include <jni.h>

typedef uint64_t ovrRequest;
typedef uint64_t ovrID;
typedef struct ovrMessage* ovrMessageHandle;
typedef struct ovrError* ovrErrorHandle;
typedef struct ovrUser* ovrUserHandle;
typedef struct ovrUserAccountAgeCategory* ovrUserAccountAgeCategoryHandle;
typedef struct ovrLeaderboardEntry* ovrLeaderboardEntryHandle;
typedef struct ovrLeaderboardEntryArray* ovrLeaderboardEntryArrayHandle;
typedef struct ovrLeaderboardUpdateStatus* ovrLeaderboardUpdateStatusHandle;
typedef struct ovrAchievementProgress* ovrAchievementProgressHandle;
typedef struct ovrAchievementProgressArray* ovrAchievementProgressArrayHandle;
typedef struct ovrAchievementUpdate* ovrAchievementUpdateHandle;
typedef struct ovrProduct* ovrProductHandle;
typedef struct ovrProductArray* ovrProductArrayHandle;
typedef struct ovrPurchase* ovrPurchaseHandle;
typedef struct ovrPurchaseArray* ovrPurchaseArrayHandle;
typedef struct ovrPrice* ovrPriceHandle;

typedef enum ovrAccountAgeCategory_ { ovrAccountAgeCategory_Unknown, ovrAccountAgeCategory_Ch, ovrAccountAgeCategory_Tn, ovrAccountAgeCategory_Ad } ovrAccountAgeCategory;
typedef enum ovrLeaderboardFilterType_ { ovrLeaderboard_FilterNone, ovrLeaderboard_FilterFriends, ovrLeaderboard_FilterUnknown, ovrLeaderboard_FilterUserIds } ovrLeaderboardFilterType;
typedef enum ovrLeaderboardStartAt_ { ovrLeaderboard_StartAtTop, ovrLeaderboard_StartAtCenteredOnViewer, ovrLeaderboard_StartAtCenteredOnViewerOrTop, ovrLeaderboard_StartAtUnknown } ovrLeaderboardStartAt;
typedef enum ovrProductType_ { ovrProductType_Unknown, ovrProductType_DURABLE, ovrProductType_CONSUMABLE, ovrProductType_SUBSCRIPTION } ovrProductType;

constexpr ovrRequest invalidRequestID = 0;

// X(return type, name, parameters)
#define HOST_OVR_FUNCTIONS(X) \
  X(ovrRequest, ovr_PlatformInitializeAndroidAsynchronous, (const char* appId, jobject activityObject, JNIEnv* jni)) \
  X(ovrMessageHandle, ovr_PopMessage, ()) \
  X(void, ovr_FreeMessage, (ovrMessageHandle)) \
  X(ovrRequest, ovr_Message_GetRequestID, (ovrMessageHandle)) \
  X(bool, ovr_Message_IsError, (ovrMessageHandle)) \
  X(ovrErrorHandle, ovr_Message_GetError, (ovrMessageHandle)) \
  X(ovrUserHandle, ovr_Message_GetUser, (ovrMessageHandle)) \
  X(ovrUserAccountAgeCategoryHandle, ovr_Message_GetUserAccountAgeCategory, (ovrMessageHandle)) \
  X(ovrLeaderboardEntryArrayHandle, ovr_Message_GetLeaderboardEntryArray, (ovrMessageHandle)) \
  X(ovrLeaderboardUpdateStatusHandle, ovr_Message_GetLeaderboardUpdateStatus, (ovrMessageHandle)) \
  X(ovrAchievementProgressArrayHandle, ovr_Message_GetAchievementProgressArray, (ovrMessageHandle)) \
  X(ovrAchievementUpdateHandle, ovr_Message_GetAchievementUpdate, (ovrMessageHandle)) \
  X(ovrProductArrayHandle, ovr_Message_GetProductArray, (ovrMessageHandle)) \
  X(ovrPurchaseHandle, ovr_Message_GetPurchase, (ovrMessageHandle)) \
  X(ovrPurchaseArrayHandle, ovr_Message_GetPurchaseArray, (ovrMessageHandle)) \
  X(int, ovr_Error_GetCode, (ovrErrorHandle)) \
  X(const char*, ovr_Error_GetMessage, (ovrErrorHandle)) \
  X(ovrRequest, ovr_Entitlement_GetIsViewerEntitled, ()) \
  X(ovrRequest, ovr_User_GetLoggedInUser, ()) \
  X(ovrID, ovr_User_GetID, (ovrUserHandle)) \
  X(const char*, ovr_User_GetDisplayName, (ovrUserHandle)) \
  X(const char*, ovr_User_GetOculusID, (ovrUserHandle)) \
  X(const char*, ovr_User_GetImageUrl, (ovrUserHandle)) \
  X(ovrRequest, ovr_UserAgeCategory_Get, ()) \
  X(ovrAccountAgeCategory, ovr_UserAccountAgeCategory_GetAgeCategory, (ovrUserAccountAgeCategoryHandle)) \
  X(ovrRequest, ovr_Leaderboard_WriteEntry, (const char* leaderboardName, long long score, const void* extraData, unsigned int extraDataLength, bool forceUpdate)) \
  X(ovrRequest, ovr_Leaderboard_GetEntries, (const char* leaderboardName, int limit, ovrLeaderboardFilterType filter, ovrLeaderboardStartAt startAt)) \
  X(bool, ovr_LeaderboardUpdateStatus_GetDidUpdate, (ovrLeaderboardUpdateStatusHandle)) \
  X(size_t, ovr_LeaderboardEntryArray_GetSize, (ovrLeaderboardEntryArrayHandle)) \
  X(ovrLeaderboardEntryHandle, ovr_LeaderboardEntryArray_GetElement, (ovrLeaderboardEntryArrayHandle, size_t index)) \
  X(unsigned long long, ovr_LeaderboardEntryArray_GetTotalCount, (ovrLeaderboardEntryArrayHandle)) \
  X(bool, ovr_LeaderboardEntryArray_HasNextPage, (ovrLeaderboardEntryArrayHandle)) \
  X(int, ovr_LeaderboardEntry_GetRank, (ovrLeaderboardEntryHandle)) \
  X(long long, ovr_LeaderboardEntry_GetScore, (ovrLeaderboardEntryHandle)) \
  X(unsigned long long, ovr_LeaderboardEntry_GetTimestamp, (ovrLeaderboardEntryHandle)) \
  X(ovrUserHandle, ovr_LeaderboardEntry_GetUser, (ovrLeaderboardEntryHandle)) \
  X(const char*, ovr_LeaderboardEntry_GetExtraData, (ovrLeaderboardEntryHandle)) \
  X(unsigned int, ovr_LeaderboardEntry_GetExtraDataLength, (ovrLeaderboardEntryHandle)) \
  X(ovrRequest, ovr_Achievements_Unlock, (const char* name)) \
  X(ovrRequest, ovr_Achievements_AddCount, (const char* name, unsigned long long count)) \
  X(ovrRequest, ovr_Achievements_AddFields, (const char* name, const char* fields)) \
  X(ovrRequest, ovr_Achievements_GetAllProgress, ()) \
  X(bool, ovr_AchievementUpdate_GetJustUnlocked, (ovrAchievementUpdateHandle)) \
  X(size_t, ovr_AchievementProgressArray_GetSize, (ovrAchievementProgressArrayHandle)) \
  X(ovrAchievementProgressHandle, ovr_AchievementProgressArray_GetElement, (ovrAchievementProgressArrayHandle, size_t index)) \
  X(const char*, ovr_AchievementProgress_GetName, (ovrAchievementProgressHandle)) \
  X(bool, ovr_AchievementProgress_GetIsUnlocked, (ovrAchievementProgressHandle)) \
  X(unsigned long long, ovr_AchievementProgress_GetCount, (ovrAchievementProgressHandle)) \
  X(const char*, ovr_AchievementProgress_GetBitfield, (ovrAchievementProgressHandle)) \
  X(unsigned long long, ovr_AchievementProgress_GetUnlockTime, (ovrAchievementProgressHandle)) \
  X(ovrRequest, ovr_IAP_GetProductsBySKU, (const char** skus, int count)) \
  X(ovrRequest, ovr_IAP_GetNextProductArrayPage, (ovrProductArrayHandle)) \
  X(ovrRequest, ovr_IAP_GetViewerPurchases, ()) \
  X(ovrRequest, ovr_IAP_GetNextPurchaseArrayPage, (ovrPurchaseArrayHandle)) \
  X(ovrRequest, ovr_IAP_LaunchCheckoutFlow, (const char* sku)) \
  X(ovrRequest, ovr_IAP_ConsumePurchase, (const char* sku)) \
  X(size_t, ovr_ProductArray_GetSize, (ovrProductArrayHandle)) \
  X(ovrProductHandle, ovr_ProductArray_GetElement, (ovrProductArrayHandle, size_t index)) \
  X(bool, ovr_ProductArray_HasNextPage, (ovrProductArrayHandle)) \
  X(const char*, ovr_Product_GetSKU, (ovrProductHandle)) \
  X(const char*, ovr_Product_GetName, (ovrProductHandle)) \
  X(const char*, ovr_Product_GetDescription, (ovrProductHandle)) \
  X(const char*, ovr_Product_GetFormattedPrice, (ovrProductHandle)) \
  X(ovrProductType, ovr_Product_GetType, (ovrProductHandle)) \
  X(ovrPriceHandle, ovr_Product_GetPrice, (ovrProductHandle)) \
  X(unsigned int, ovr_Price_GetAmountInHundredths, (ovrPriceHandle)) \
  X(const char*, ovr_Price_GetCurrency, (ovrPriceHandle)) \
  X(size_t, ovr_PurchaseArray_GetSize, (ovrPurchaseArrayHandle)) \
  X(ovrPurchaseHandle, ovr_PurchaseArray_GetElement, (ovrPurchaseArrayHandle, size_t index)) \
  X(bool, ovr_PurchaseArray_HasNextPage, (ovrPurchaseArrayHandle)) \
  X(const char*, ovr_Purchase_GetSKU, (ovrPurchaseHandle)) \
  X(const char*, ovr_Purchase_GetPurchaseStrID, (ovrPurchaseHandle)) \
  X(ovrProductType, ovr_Purchase_GetType, (ovrPurchaseHandle)) \
  X(unsigned long long, ovr_Purchase_GetGrantTime, (ovrPurchaseHandle)) \
  X(unsigned long long, ovr_Purchase_GetExpirationTime, (ovrPurchaseHandle)) \
  X(const char*, ovr_Purchase_GetDeveloperPayload, (ovrPurchaseHandle))

namespace host::ovr {
#define HOST_OVR_DECLARE(ret, name, params) inline ret (*name) params = nullptr;
HOST_OVR_FUNCTIONS(HOST_OVR_DECLARE)
#undef HOST_OVR_DECLARE
// dlopen("libovrplatformloader.so") and every function above; false (and nothing resolved) when the APK has no
// loader or it lacks one of them. Repeated calls answer the first one's result.
bool load();
}  // namespace host::ovr
