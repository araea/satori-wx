#pragma once
#include <stddef.h>

namespace satori {

// JNI symbols for the arm64 WeChat 8.0.80 build (versionCode 3220). Keep each entry in
// key order: this list also defines the cache keys and the offline checker's schema.
inline constexpr char kWxBuiltinLabel[] = "8.0.80";
#define WX_NAME_LIST(X)                                                                                                                    \
    /* Text and dispatch */                                                                                                                \
    X(SceneDispatcherCls, "com.tencent.mm.network.s")                                                                                      \
    X(SceneCallbackCls, "com.tencent.mm.modelbase.u0")                                                                                     \
    X(DoSceneDesc, "(Lcom/tencent/mm/network/s;Lcom/tencent/mm/modelbase/u0;)I")                                                           \
    X(ThreadLooper, "none")                                                                                                                \
    X(SendSceneCls, "q61.s0")                                                                                                              \
    X(SendSceneLocalIdName, "f")                                                                                                           \
    X(NoopCallbackCls, "com.tencent.mm.network.z2")                                                                                        \
    X(PushCoreCls, "com.tencent.mm.network.b3")                                                                                            \
    X(PushCoreDispatcherName, "c")                                                                                                         \
    X(PushCoreDispatcherDesc, "()Lcom/tencent/mm/network/j1;")                                                                             \
    X(NetQueueCls, "com.tencent.mm.modelbase.s1")                                                                                          \
    X(NetQueueSingletonName, "y")                                                                                                          \
    X(NetQueueSingletonDesc, "Lcom/tencent/mm/modelbase/s1;")                                                                              \
    X(NetQueueDispatcherName, "k")                                                                                                         \
    X(NetQueueDispatcherDesc, "()Lcom/tencent/mm/network/s;")                                                                              \
    /* Recall and the message store */                                                                                                     \
    X(RevokeCls, "com.tencent.mm.modelsimple.d1")                                                                                          \
    X(RevokeCtorDesc, "(Lcom/tencent/mm/storage/f9;Ljava/lang/String;Ljava/lang/String;)V")                                                \
    X(MsgInfoCls, "com.tencent.mm.storage.f9")                                                                                             \
    X(MsgInfoIsSendField, "field_isSend")                                                                                                  \
    X(StoreHolderCls, "yx0.k0")                                                                                                            \
    X(StoreHolderFieldName, "A1")                                                                                                          \
    X(StoreHolderFieldDesc, "Lyx0/j0;")                                                                                                    \
    X(StoreCls, "yx0.j0")                                                                                                                  \
    X(StoreGetName, "k")                                                                                                                   \
    X(StoreGetDesc, "(Ljava/lang/String;J)Lcom/tencent/mm/storage/f9;")                                                                    \
    /* Service registry and chat initialization */                                                                                         \
    X(LocatorCls, "fi5.n0")                                                                                                                \
    X(LocatorGetName, "c")                                                                                                                 \
    X(LocatorGetDesc, "(Ljava/lang/Class;)Lfi5/m;")                                                                                        \
    X(PrepareCls, "com.tencent.mm.pluginsdk.ui.tools.p0")                                                                                  \
    X(PrepareName, "a")                                                                                                                    \
    /* Images */                                                                                                                           \
    X(ImageServiceCls, "pt.d1")                                                                                                            \
    X(ImageSendName, "Uj")                                                                                                                 \
    X(ImageSendDesc, "(Lta0/g;)Lkotlinx/coroutines/flow/j;")                                                                               \
    X(ImageParamsCls, "ta0.g")                                                                                                             \
    X(ImageParamsCtorDesc, "(Ljava/lang/String;ILjava/lang/String;Ljava/lang/String;Lma0/i0;)V")                                           \
    X(ImageParamsSourceName, "k")                                                                                                          \
    X(ImageContextCls, "ma0.i0")                                                                                                           \
    X(ImageContextKindName, "a")                                                                                                           \
    X(ImageContextCallbackName, "o")                                                                                                       \
    X(ImageContextCallbackDesc, "Lw41/l7;")                                                                                                \
    X(ImageCallbackCls, "w41.l7")                                                                                                          \
    /* Files, quotes and merged forwards */                                                                                                \
    X(AppMsgCls, "com.tencent.mm.pluginsdk.model.app.k0")                                                                                  \
    X(AppMsgAttachDirName, "k")                                                                                                            \
    X(AppMsgFreePathName, "f")                                                                                                             \
    X(AppMsgSendName, "K")                                                                                                                 \
    X(AppMsgSendDesc,                                                                                                                      \
      "(Lxx0/r;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;[B)Landroid/util/Pair;")                            \
    X(ContentCls, "xx0.r")                                                                                                                 \
    X(ContentParseName, "v")                                                                                                               \
    X(ContentParseDesc, "(Ljava/lang/String;)Lxx0/r;")                                                                                     \
    X(ContentTitleName, "f")                                                                                                               \
    X(ContentKindName, "i")                                                                                                                \
    X(ContentQuoteName, "x2")                                                                                                              \
    X(QuoteItemCls, "com.tencent.mm.plugin.msgquote.model.MsgQuoteItem")                                                                   \
    X(QuoteItemTypeName, "d")                                                                                                              \
    X(QuoteItemSvrName, "e")                                                                                                               \
    X(QuoteItemFromName, "f")                                                                                                              \
    X(QuoteItemChatName, "g")                                                                                                              \
    X(QuoteItemDisplayName, "h")                                                                                                           \
    X(QuoteItemSourceName, "i")                                                                                                            \
    X(QuoteItemContentName, "m")                                                                                                           \
    X(QuoteItemMergedName, "n")                                                                                                            \
    X(QuoteItemStridName, "p")                                                                                                             \
    X(QuoteItemCreatedName, "q")                                                                                                           \
    /* Video */                                                                                                                            \
    X(VideoServiceCls, "rb5.s")                                                                                                            \
    X(VideoSendName, "Fj")                                                                                                                 \
    X(VideoSendDesc, "(Lfj0/a3;Ljava/lang/String;)Z")                                                                                      \
    X(VideoElementCls, "fj0.a3")                                                                                                           \
    X(VideoElementCtorDesc, "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;ZILfj0/x2;Lw41/l7;)V")                                 \
    X(VideoCrossCls, "fj0.x2")                                                                                                             \
    X(VideoCrossCtorDesc,                                                                                                                  \
      "(Lw41/j7;Lgd5/jo6;Ljava/lang/String;Lgd5/h97;Ljava/lang/String;Lgd5/iq4;ZLfj0/v2;Ljava/lang/String;Lga5/f;ZZZLjava/lang/String;)V") \
    /* Voice */                                                                                                                            \
    X(VoiceLogicCls, "q71.e1")                                                                                                             \
    X(VoiceStartName, "h")                                                                                                                 \
    X(VoiceFinishName, "u")                                                                                                                \
    X(VoiceFinishDesc, "(Ljava/lang/String;IILcom/tencent/mm/storage/f9;Ljava/lang/String;)Z")                                             \
    X(VoicePathsCls, "ep3.u0")                                                                                                             \
    X(VoicePathName, "ik")                                                                                                                 \
    X(VoicePathDesc, "(Ljv5/x;Ljava/lang/String;ZZ)Ljava/lang/String;")                                                                    \
    X(VoiceKindCls, "jv5.x")                                                                                                               \
    X(VoiceKindFieldName, "j")                                                                                                             \
    X(VoiceKindFieldDesc, "Ljv5/x;")                                                                                                       \
    X(VoiceSubCoreCls, "q71.w0")                                                                                                           \
    X(VoiceUploaderOfName, "Gj")                                                                                                           \
    X(VoiceUploaderOfDesc, "()Lbm/z0;")                                                                                                    \
    X(VoiceUploaderCls, "bm.z0")                                                                                                           \
    X(VoiceUploaderRunName, "e")                                                                                                           \
    /* Group management */                                                                                                                 \
    X(RoomKickCls, "tn.q")                                                                                                                 \
    X(RoomAdminAddCls, "tn.b")                                                                                                             \
    X(RoomAdminDelCls, "tn.f")                                                                                                             \
    X(RoomCgiBaseCls, "com.tencent.mm.modelbase.i")                                                                                        \
    X(RoomCgiReqName, "f")                                                                                                                 \
    X(RoomCgiReqDesc, "Lcom/tencent/mm/modelbase/o;")                                                                                      \
    X(RoomRunnerCls, "com.tencent.mm.modelbase.a3")                                                                                        \
    X(RoomRunnerName, "d")                                                                                                                 \
    X(RoomRunnerDesc, "(Lcom/tencent/mm/modelbase/o;Lcom/tencent/mm/modelbase/f3;Z)Lcom/tencent/mm/modelbase/n1;")                         \
    /* Pat (拍一拍) */                                                                                                                     \
    X(PatServiceCls, "nw3.j")                                                                                                              \
    X(PatManagerCls, "mw3.l")                                                                                                              \
    X(PatInsertName, "Rj")                                                                                                                 \
    X(PatSceneCls, "pw3.b")

enum WxKey {
#define X(key, value) k##key,
    WX_NAME_LIST(X)
#undef X
        kWxKeyCount
};

struct WxNames {
    const char *label;
    const char *value[kWxKeyCount]; // complete, immutable after publication
};

// A discovered set, if available, precedes the built-in set.
int WxNamesCount();
const WxNames &WxNamesAt(int index);
const WxNames &WxNamesNewestBuiltin();
const WxNames *WxNamesByLabel(const char *label);
// Copies a complete discovered set, leaving existing references valid.
bool WxNamesInstall(const char *label, const char *const *values);
const char *WxKeyId(WxKey key);
int WxKeyByName(const char *id);
// Copies dotted class names in slash form (a/b/C) or as a JNI descriptor (La/b/C;).
const char *WxSlash(const char *dotted, char *out, size_t size);
const char *WxClassDesc(const char *dotted, char *out, size_t size);
} // namespace satori
