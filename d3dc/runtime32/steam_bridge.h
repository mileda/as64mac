// Steam bridge (stage 1): the game's steam_api.dll calls -> the native macOS libsteam_api.dylib, dlopened at
// SteamAPI_Init when MOW4MAC_STEAM=1. Off (the default) or if the library/client is missing, everything stays offline
// (mow_stubs.c). Account writes (achievements/stats) also need MOW4MAC_STEAM_WRITE=1.
#pragma once
#include <stdbool.h>
#include <stdint.h>

// The guest interface objects (mow_stubs.c STEAM_VT order).
enum { S_APPS, S_CONTROLLER, S_FRIENDS, S_GAMESERVER, S_HTML, S_HTTP, S_INVENTORY, S_MATCHMAKING, S_NETWORKING,
       S_REMOTESTORAGE, S_UGC, S_USER, S_USERSTATS, S_UTILS, S_GSNETWORKING, S_N };

// The library's flat C API we use (shared with runtime/steam_test.c). Accessors are the pinned copy's versions
// (build/steam/libsteam_api.dylib); the guest's old interface versions are mapped slot by slot in steam_bridge.c.
typedef struct { int32_t user, id; uint8_t *param; int32_t size; } SteamCallbackMsg;  // CallbackMsg_t (offsets match pack 4)
#define STEAM_SYMS(X)                                                                                                 \
    X(int, SteamAPI_InitFlat, (char *err))                                                                            \
    X(void, SteamAPI_Shutdown, (void))                                                                                \
    X(bool, SteamAPI_IsSteamRunning, (void))                                                                          \
    X(int32_t, SteamAPI_GetHSteamPipe, (void))                                                                        \
    X(void, SteamAPI_ManualDispatch_Init, (void))                                                                     \
    X(void, SteamAPI_ManualDispatch_RunFrame, (int32_t pipe))                                                         \
    X(bool, SteamAPI_ManualDispatch_GetNextCallback, (int32_t pipe, SteamCallbackMsg *m))                             \
    X(void, SteamAPI_ManualDispatch_FreeLastCallback, (int32_t pipe))                                                 \
    X(bool, SteamAPI_ManualDispatch_GetAPICallResult, (int32_t pipe, uint64_t call, void *p, int n, int id, bool *f)) \
    X(void *, SteamAPI_SteamUser_v024, (void))                                                                        \
    X(void *, SteamAPI_SteamFriends_v018, (void))                                                                     \
    X(void *, SteamAPI_SteamUserStats_v013, (void))                                                                   \
    X(void *, SteamAPI_SteamApps_v009, (void))                                                                        \
    X(void *, SteamAPI_SteamUtils_v011, (void))                                                                       \
    X(int32_t, SteamAPI_ISteamUser_GetHSteamUser, (void *))                                                           \
    X(bool, SteamAPI_ISteamUser_BLoggedOn, (void *))                                                                  \
    X(uint64_t, SteamAPI_ISteamUser_GetSteamID, (void *))                                                             \
    X(int, SteamAPI_ISteamUser_GetPlayerSteamLevel, (void *))                                                         \
    X(const char *, SteamAPI_ISteamFriends_GetPersonaName, (void *))                                                  \
    X(bool, SteamAPI_ISteamUserStats_GetStatInt32, (void *, const char *, int32_t *))                                 \
    X(bool, SteamAPI_ISteamUserStats_GetStatFloat, (void *, const char *, float *))                                   \
    X(bool, SteamAPI_ISteamUserStats_GetAchievement, (void *, const char *, bool *))                                  \
    X(bool, SteamAPI_ISteamUserStats_GetAchievementAndUnlockTime, (void *, const char *, bool *, uint32_t *))         \
    X(const char *, SteamAPI_ISteamUserStats_GetAchievementDisplayAttribute, (void *, const char *, const char *))    \
    X(uint32_t, SteamAPI_ISteamUserStats_GetNumAchievements, (void *))                                                \
    X(const char *, SteamAPI_ISteamUserStats_GetAchievementName, (void *, uint32_t))                                  \
    X(bool, SteamAPI_ISteamUserStats_SetStatInt32, (void *, const char *, int32_t))                                   \
    X(bool, SteamAPI_ISteamUserStats_SetStatFloat, (void *, const char *, float))                                     \
    X(bool, SteamAPI_ISteamUserStats_SetAchievement, (void *, const char *))                                         \
    X(bool, SteamAPI_ISteamUserStats_ClearAchievement, (void *, const char *))                                       \
    X(bool, SteamAPI_ISteamUserStats_StoreStats, (void *))                                                            \
    X(bool, SteamAPI_ISteamUserStats_IndicateAchievementProgress, (void *, const char *, uint32_t, uint32_t))         \
    X(uint64_t, SteamAPI_ISteamUserStats_RequestUserStats, (void *, uint64_t))                                        \
    X(bool, SteamAPI_ISteamUserStats_GetUserStatInt32, (void *, uint64_t, const char *, int32_t *))                   \
    X(bool, SteamAPI_ISteamUserStats_GetUserStatFloat, (void *, uint64_t, const char *, float *))                     \
    X(bool, SteamAPI_ISteamUserStats_GetUserAchievement, (void *, uint64_t, const char *, bool *))                    \
    X(bool, SteamAPI_ISteamUserStats_GetUserAchievementAndUnlockTime, (void *, uint64_t, const char *, bool *, uint32_t *)) \
    X(bool, SteamAPI_ISteamApps_BIsSubscribed, (void *))                                                              \
    X(bool, SteamAPI_ISteamApps_BIsLowViolence, (void *))                                                             \
    X(bool, SteamAPI_ISteamApps_BIsCybercafe, (void *))                                                               \
    X(const char *, SteamAPI_ISteamApps_GetCurrentGameLanguage, (void *))                                             \
    X(const char *, SteamAPI_ISteamApps_GetAvailableGameLanguages, (void *))                                          \
    X(bool, SteamAPI_ISteamApps_BIsSubscribedApp, (void *, uint32_t))                                                 \
    X(int, SteamAPI_ISteamApps_GetDLCCount, (void *))                                                                 \
    X(bool, SteamAPI_ISteamApps_BGetDLCDataByIndex, (void *, int, uint32_t *, bool *, char *, int))                   \
    X(int, SteamAPI_ISteamApps_GetAppBuildId, (void *))                                                               \
    X(uint32_t, SteamAPI_ISteamUtils_GetSecondsSinceAppActive, (void *))                                              \
    X(uint32_t, SteamAPI_ISteamUtils_GetSecondsSinceComputerActive, (void *))                                         \
    X(int, SteamAPI_ISteamUtils_GetConnectedUniverse, (void *))                                                       \
    X(uint32_t, SteamAPI_ISteamUtils_GetServerRealTime, (void *))                                                     \
    X(const char *, SteamAPI_ISteamUtils_GetIPCountry, (void *))                                                      \
    X(uint8_t, SteamAPI_ISteamUtils_GetCurrentBatteryPower, (void *))                                                 \
    X(uint32_t, SteamAPI_ISteamUtils_GetAppID, (void *))                                                              \
    X(const char *, SteamAPI_ISteamUtils_GetSteamUILanguage, (void *))                                               \
    STEAM_SYMS_MP(X)

// Stages 3+4 (lobbies, P2P, game server, voice, auth, friends). CSteamIDs are uint64 in the flat API.
typedef uint64_t u64;
typedef struct { uint8_t ip[16]; int32_t type; } SteamIPAddress;  // SteamIPAddress_t (IPv4 in the first 4 bytes)
#define STEAM_SYMS_MP(X)                                                                                              \
    X(void *, SteamAPI_SteamMatchmaking_v009, (void))                                                                 \
    X(void *, SteamAPI_SteamNetworking_v006, (void))                                                                  \
    X(void *, SteamAPI_SteamGameServer_v016, (void))                                                                  \
    X(void *, SteamAPI_SteamGameServerNetworking_v006, (void))                                                        \
    X(int, SteamInternal_GameServer_Init_V2, (uint32_t, uint16_t, uint16_t, int, const char *, const char *, char *)) \
    X(void, SteamGameServer_Shutdown, (void))                                                                         \
    X(int32_t, SteamGameServer_GetHSteamPipe, (void))                                                                 \
    X(u64, SteamAPI_ISteamMatchmaking_RequestLobbyList, (void *))                                                     \
    X(void, SteamAPI_ISteamMatchmaking_AddRequestLobbyListStringFilter, (void *, const char *, const char *, int))    \
    X(void, SteamAPI_ISteamMatchmaking_AddRequestLobbyListNumericalFilter, (void *, const char *, int, int))          \
    X(void, SteamAPI_ISteamMatchmaking_AddRequestLobbyListNearValueFilter, (void *, const char *, int))               \
    X(void, SteamAPI_ISteamMatchmaking_AddRequestLobbyListFilterSlotsAvailable, (void *, int))                        \
    X(void, SteamAPI_ISteamMatchmaking_AddRequestLobbyListDistanceFilter, (void *, int))                              \
    X(void, SteamAPI_ISteamMatchmaking_AddRequestLobbyListResultCountFilter, (void *, int))                           \
    X(void, SteamAPI_ISteamMatchmaking_AddRequestLobbyListCompatibleMembersFilter, (void *, u64))                     \
    X(u64, SteamAPI_ISteamMatchmaking_GetLobbyByIndex, (void *, int))                                                 \
    X(u64, SteamAPI_ISteamMatchmaking_CreateLobby, (void *, int, int))                                                \
    X(u64, SteamAPI_ISteamMatchmaking_JoinLobby, (void *, u64))                                                       \
    X(void, SteamAPI_ISteamMatchmaking_LeaveLobby, (void *, u64))                                                     \
    X(bool, SteamAPI_ISteamMatchmaking_InviteUserToLobby, (void *, u64, u64))                                         \
    X(int, SteamAPI_ISteamMatchmaking_GetNumLobbyMembers, (void *, u64))                                              \
    X(u64, SteamAPI_ISteamMatchmaking_GetLobbyMemberByIndex, (void *, u64, int))                                      \
    X(const char *, SteamAPI_ISteamMatchmaking_GetLobbyData, (void *, u64, const char *))                             \
    X(bool, SteamAPI_ISteamMatchmaking_SetLobbyData, (void *, u64, const char *, const char *))                       \
    X(int, SteamAPI_ISteamMatchmaking_GetLobbyDataCount, (void *, u64))                                               \
    X(bool, SteamAPI_ISteamMatchmaking_GetLobbyDataByIndex, (void *, u64, int, char *, int, char *, int))             \
    X(bool, SteamAPI_ISteamMatchmaking_DeleteLobbyData, (void *, u64, const char *))                                  \
    X(const char *, SteamAPI_ISteamMatchmaking_GetLobbyMemberData, (void *, u64, u64, const char *))                  \
    X(void, SteamAPI_ISteamMatchmaking_SetLobbyMemberData, (void *, u64, const char *, const char *))                 \
    X(bool, SteamAPI_ISteamMatchmaking_SendLobbyChatMsg, (void *, u64, const void *, int))                            \
    X(int, SteamAPI_ISteamMatchmaking_GetLobbyChatEntry, (void *, u64, int, u64 *, void *, int, int32_t *))           \
    X(bool, SteamAPI_ISteamMatchmaking_RequestLobbyData, (void *, u64))                                               \
    X(void, SteamAPI_ISteamMatchmaking_SetLobbyGameServer, (void *, u64, uint32_t, uint16_t, u64))                    \
    X(bool, SteamAPI_ISteamMatchmaking_GetLobbyGameServer, (void *, u64, uint32_t *, uint16_t *, u64 *))              \
    X(bool, SteamAPI_ISteamMatchmaking_SetLobbyMemberLimit, (void *, u64, int))                                       \
    X(int, SteamAPI_ISteamMatchmaking_GetLobbyMemberLimit, (void *, u64))                                             \
    X(bool, SteamAPI_ISteamMatchmaking_SetLobbyType, (void *, u64, int))                                              \
    X(bool, SteamAPI_ISteamMatchmaking_SetLobbyJoinable, (void *, u64, bool))                                         \
    X(u64, SteamAPI_ISteamMatchmaking_GetLobbyOwner, (void *, u64))                                                   \
    X(bool, SteamAPI_ISteamMatchmaking_SetLobbyOwner, (void *, u64, u64))                                             \
    X(bool, SteamAPI_ISteamMatchmaking_SetLinkedLobby, (void *, u64, u64))                                            \
    X(bool, SteamAPI_ISteamNetworking_SendP2PPacket, (void *, u64, const void *, uint32_t, int, int))                 \
    X(bool, SteamAPI_ISteamNetworking_IsP2PPacketAvailable, (void *, uint32_t *, int))                                \
    X(bool, SteamAPI_ISteamNetworking_ReadP2PPacket, (void *, void *, uint32_t, uint32_t *, u64 *, int))              \
    X(bool, SteamAPI_ISteamNetworking_AcceptP2PSessionWithUser, (void *, u64))                                        \
    X(bool, SteamAPI_ISteamNetworking_CloseP2PSessionWithUser, (void *, u64))                                         \
    X(bool, SteamAPI_ISteamNetworking_CloseP2PChannelWithUser, (void *, u64, int))                                    \
    X(bool, SteamAPI_ISteamNetworking_GetP2PSessionState, (void *, u64, void *))                                      \
    X(bool, SteamAPI_ISteamNetworking_AllowP2PPacketRelay, (void *, bool))                                            \
    X(void, SteamAPI_ISteamGameServer_SetProduct, (void *, const char *))                                             \
    X(void, SteamAPI_ISteamGameServer_SetGameDescription, (void *, const char *))                                     \
    X(void, SteamAPI_ISteamGameServer_SetModDir, (void *, const char *))                                              \
    X(void, SteamAPI_ISteamGameServer_SetDedicatedServer, (void *, bool))                                             \
    X(void, SteamAPI_ISteamGameServer_LogOn, (void *, const char *))                                                  \
    X(void, SteamAPI_ISteamGameServer_LogOnAnonymous, (void *))                                                       \
    X(void, SteamAPI_ISteamGameServer_LogOff, (void *))                                                               \
    X(bool, SteamAPI_ISteamGameServer_BLoggedOn, (void *))                                                            \
    X(bool, SteamAPI_ISteamGameServer_BSecure, (void *))                                                              \
    X(u64, SteamAPI_ISteamGameServer_GetSteamID, (void *))                                                            \
    X(bool, SteamAPI_ISteamGameServer_WasRestartRequested, (void *))                                                  \
    X(void, SteamAPI_ISteamGameServer_SetMaxPlayerCount, (void *, int))                                               \
    X(void, SteamAPI_ISteamGameServer_SetBotPlayerCount, (void *, int))                                               \
    X(void, SteamAPI_ISteamGameServer_SetServerName, (void *, const char *))                                          \
    X(void, SteamAPI_ISteamGameServer_SetMapName, (void *, const char *))                                             \
    X(void, SteamAPI_ISteamGameServer_SetPasswordProtected, (void *, bool))                                           \
    X(void, SteamAPI_ISteamGameServer_SetSpectatorPort, (void *, uint16_t))                                           \
    X(void, SteamAPI_ISteamGameServer_SetSpectatorServerName, (void *, const char *))                                 \
    X(void, SteamAPI_ISteamGameServer_ClearAllKeyValues, (void *))                                                    \
    X(void, SteamAPI_ISteamGameServer_SetKeyValue, (void *, const char *, const char *))                              \
    X(void, SteamAPI_ISteamGameServer_SetGameTags, (void *, const char *))                                            \
    X(void, SteamAPI_ISteamGameServer_SetGameData, (void *, const char *))                                            \
    X(void, SteamAPI_ISteamGameServer_SetRegion, (void *, const char *))                                              \
    X(u64, SteamAPI_ISteamGameServer_CreateUnauthenticatedUserConnection, (void *))                                   \
    X(bool, SteamAPI_ISteamGameServer_BUpdateUserData, (void *, u64, const char *, uint32_t))                         \
    X(uint32_t, SteamAPI_ISteamGameServer_GetAuthSessionTicket, (void *, void *, int, uint32_t *, const void *))      \
    X(int, SteamAPI_ISteamGameServer_BeginAuthSession, (void *, const void *, int, u64))                              \
    X(void, SteamAPI_ISteamGameServer_EndAuthSession, (void *, u64))                                                  \
    X(void, SteamAPI_ISteamGameServer_CancelAuthTicket, (void *, uint32_t))                                           \
    X(int, SteamAPI_ISteamGameServer_UserHasLicenseForApp, (void *, u64, uint32_t))                                   \
    X(bool, SteamAPI_ISteamGameServer_RequestUserGroupStatus, (void *, u64, u64))                                     \
    X(void, SteamAPI_ISteamGameServer_GetGameplayStats, (void *))                                                     \
    X(u64, SteamAPI_ISteamGameServer_GetServerReputation, (void *))                                                   \
    X(SteamIPAddress, SteamAPI_ISteamGameServer_GetPublicIP, (void *))                                                \
    X(bool, SteamAPI_ISteamGameServer_HandleIncomingPacket, (void *, const void *, int, uint32_t, uint16_t))          \
    X(int, SteamAPI_ISteamGameServer_GetNextOutgoingPacket, (void *, void *, int, uint32_t *, uint16_t *))            \
    X(void, SteamAPI_ISteamGameServer_SetAdvertiseServerActive, (void *, bool))                                       \
    X(void, SteamAPI_ISteamUser_StartVoiceRecording, (void *))                                                        \
    X(void, SteamAPI_ISteamUser_StopVoiceRecording, (void *))                                                         \
    X(int, SteamAPI_ISteamUser_GetAvailableVoice, (void *, uint32_t *, uint32_t *, uint32_t))                         \
    X(int, SteamAPI_ISteamUser_GetVoice, (void *, bool, void *, uint32_t, uint32_t *, bool, void *, uint32_t, uint32_t *, uint32_t)) \
    X(int, SteamAPI_ISteamUser_DecompressVoice, (void *, const void *, uint32_t, void *, uint32_t, uint32_t *, uint32_t)) \
    X(uint32_t, SteamAPI_ISteamUser_GetVoiceOptimalSampleRate, (void *))                                              \
    X(uint32_t, SteamAPI_ISteamUser_GetAuthSessionTicket, (void *, void *, int, uint32_t *, const void *))            \
    X(int, SteamAPI_ISteamUser_BeginAuthSession, (void *, const void *, int, u64))                                    \
    X(void, SteamAPI_ISteamUser_EndAuthSession, (void *, u64))                                                        \
    X(void, SteamAPI_ISteamUser_CancelAuthTicket, (void *, uint32_t))                                                 \
    X(int, SteamAPI_ISteamUser_UserHasLicenseForApp, (void *, u64, uint32_t))                                         \
    X(bool, SteamAPI_ISteamUser_BIsBehindNAT, (void *))                                                               \
    X(void, SteamAPI_ISteamUser_AdvertiseGame, (void *, u64, uint32_t, uint16_t))                                     \
    X(u64, SteamAPI_ISteamUser_RequestEncryptedAppTicket, (void *, void *, int))                                      \
    X(bool, SteamAPI_ISteamUser_GetEncryptedAppTicket, (void *, void *, int, uint32_t *))                             \
    X(int, SteamAPI_ISteamFriends_GetPersonaState, (void *))                                                          \
    X(int, SteamAPI_ISteamFriends_GetFriendCount, (void *, int))                                                      \
    X(u64, SteamAPI_ISteamFriends_GetFriendByIndex, (void *, int, int))                                               \
    X(int, SteamAPI_ISteamFriends_GetFriendRelationship, (void *, u64))                                               \
    X(int, SteamAPI_ISteamFriends_GetFriendPersonaState, (void *, u64))                                               \
    X(const char *, SteamAPI_ISteamFriends_GetFriendPersonaName, (void *, u64))                                       \
    X(bool, SteamAPI_ISteamFriends_GetFriendGamePlayed, (void *, u64, void *))                                        \
    X(int, SteamAPI_ISteamFriends_GetFriendSteamLevel, (void *, u64))                                                 \
    X(const char *, SteamAPI_ISteamFriends_GetPlayerNickname, (void *, u64))                                          \
    X(bool, SteamAPI_ISteamFriends_HasFriend, (void *, u64, int))                                                     \
    X(void, SteamAPI_ISteamFriends_SetInGameVoiceSpeaking, (void *, u64, bool))                                       \
    X(void, SteamAPI_ISteamFriends_ActivateGameOverlay, (void *, const char *))                                       \
    X(void, SteamAPI_ISteamFriends_ActivateGameOverlayToUser, (void *, const char *, u64))                            \
    X(void, SteamAPI_ISteamFriends_ActivateGameOverlayToWebPage, (void *, const char *, int))                         \
    X(void, SteamAPI_ISteamFriends_ActivateGameOverlayToStore, (void *, uint32_t, int))                               \
    X(void, SteamAPI_ISteamFriends_SetPlayedWith, (void *, u64))                                                      \
    X(void, SteamAPI_ISteamFriends_ActivateGameOverlayInviteDialog, (void *, u64))                                    \
    X(int, SteamAPI_ISteamFriends_GetSmallFriendAvatar, (void *, u64))                                                \
    X(int, SteamAPI_ISteamFriends_GetMediumFriendAvatar, (void *, u64))                                               \
    X(int, SteamAPI_ISteamFriends_GetLargeFriendAvatar, (void *, u64))                                                \
    X(bool, SteamAPI_ISteamFriends_RequestUserInformation, (void *, u64, bool))                                       \
    X(bool, SteamAPI_ISteamFriends_SetRichPresence, (void *, const char *, const char *))                             \
    X(void, SteamAPI_ISteamFriends_ClearRichPresence, (void *))                                                       \
    X(const char *, SteamAPI_ISteamFriends_GetFriendRichPresence, (void *, u64, const char *))                        \
    X(void, SteamAPI_ISteamFriends_RequestFriendRichPresence, (void *, u64))                                          \
    X(bool, SteamAPI_ISteamFriends_InviteUserToGame, (void *, u64, const char *))                                     \
    X(u64, SteamAPI_ISteamFriends_JoinClanChatRoom, (void *, u64))                                                   \
    X(u64, SteamAPI_ISteamFriends_RequestClanOfficerList, (void *, u64))                                             \
    X(u64, SteamAPI_ISteamFriends_GetClanOwner, (void *, u64))                                                        \
    X(int, SteamAPI_ISteamFriends_GetClanOfficerCount, (void *, u64))                                                 \
    X(u64, SteamAPI_ISteamFriends_GetClanOfficerByIndex, (void *, u64, int))                                          \
    X(bool, SteamAPI_ISteamFriends_LeaveClanChatRoom, (void *, u64))                                                  \
    X(int, SteamAPI_ISteamFriends_GetClanChatMemberCount, (void *, u64))                                              \
    X(u64, SteamAPI_ISteamFriends_GetChatMemberByIndex, (void *, u64, int))                                           \
    X(bool, SteamAPI_ISteamFriends_SendClanChatMessage, (void *, u64, const char *))                                  \
    X(int, SteamAPI_ISteamFriends_GetClanChatMessage, (void *, u64, int, void *, int, int32_t *, u64 *))             \
    X(bool, SteamAPI_ISteamFriends_IsClanChatAdmin, (void *, u64, u64))                                               \
    X(bool, SteamAPI_ISteamUtils_GetImageSize, (void *, int, uint32_t *, uint32_t *))                                 \
    X(bool, SteamAPI_ISteamUtils_GetImageRGBA, (void *, int, uint8_t *, int))

#ifndef STEAM_TEST
#include "cpu.h"
int steam_bridge_wanted(void);           // MOW4MAC_STEAM=1
int steam_bridge_init(void);             // SteamAPI_Init: 1 if the bridge is on
int steam_bridge_on(void);
int steam_bridge_running(void);          // SteamAPI_IsSteamRunning (loads the library)
int steam_bridge_iface(int i);           // this interface is bridged (all callers get the object)
void steam_bridge_patch(int i, uint32_t vt);  // point the bridged slots of a guest vtable at the bridge
void steam_bridge_run(CPU *c);           // SteamAPI_RunCallbacks
void steam_bridge_gs_run(CPU *c);        // SteamGameServer_RunCallbacks
int steam_bridge_gs_init(uint32_t ip, uint16_t game_port, uint16_t query_port, int mode, const char *version);
void steam_bridge_gs_shutdown(void);
int steam_bridge_gs_on(void);            // the game server is up (SteamGameServer* accessors return objects)
void steam_bridge_shutdown(void);
void steam_bridge_register(uint32_t obj, int id);
void steam_bridge_unregister(uint32_t obj);
void steam_bridge_register_result(uint32_t obj, uint64_t call);
void steam_bridge_unregister_result(uint32_t obj, uint64_t call);
#endif
