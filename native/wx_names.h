#pragma once
#include <stddef.h>

namespace satori {

// JNI symbols for the arm64 WeChat 8.0.81 build (versionCode 3240). Keep each entry in
// key order: this list also defines the offline checker's schema.
inline constexpr char kWxBuiltinLabel[] = "8.0.81";
inline constexpr int kWxVersionCode = 3240;
#define WX_NAME_LIST(X)                                                                                                                    \
    /* Text and dispatch */                                                                                                                \
    X(SceneDispatcherCls, "com.tencent.mm.network.s")                                                                                      \
    X(SceneCallbackCls, "com.tencent.mm.modelbase.u0")                                                                                     \
    X(DoSceneDesc, "(Lcom/tencent/mm/network/s;Lcom/tencent/mm/modelbase/u0;)I")                                                           \
    X(ThreadLooper, "none")                                                                                                                \
    X(SendSceneCls, "i81.s0")                                                                                                              \
    X(SendSceneLocalIdName, "f")                                                                                                           \
    X(NoopCallbackCls, "com.tencent.mm.network.z2")                                                                                        \
    X(PushCoreCls, "com.tencent.mm.network.b3")                                                                                            \
    X(PushCoreDispatcherName, "c")                                                                                                         \
    X(PushCoreDispatcherDesc, "()Lcom/tencent/mm/network/j1;")                                                                             \
    X(NetQueueCls, "com.tencent.mm.modelbase.t1")                                                                                          \
    X(NetQueueSingletonName, "y")                                                                                                          \
    X(NetQueueSingletonDesc, "Lcom/tencent/mm/modelbase/t1;")                                                                              \
    X(NetQueueDispatcherName, "k")                                                                                                         \
    X(NetQueueDispatcherDesc, "()Lcom/tencent/mm/network/s;")                                                                              \
    /* Recall and the message store */                                                                                                     \
    X(RevokeCls, "com.tencent.mm.modelsimple.e1")                                                                                          \
    X(RevokeCtorDesc, "(Lcom/tencent/mm/storage/i9;Ljava/lang/String;Ljava/lang/String;)V")                                                \
    X(MsgInfoCls, "com.tencent.mm.storage.i9")                                                                                             \
    X(MsgInfoIsSendField, "field_isSend")                                                                                                  \
    X(StoreHolderCls, "pz0.i0")                                                                                                            \
    X(StoreHolderFieldName, "u1")                                                                                                          \
    X(StoreHolderFieldDesc, "Lpz0/h0;")                                                                                                    \
    X(StoreCls, "pz0.h0")                                                                                                                  \
    X(StoreGetName, "k")                                                                                                                   \
    X(StoreGetDesc, "(Ljava/lang/String;J)Lcom/tencent/mm/storage/i9;")                                                                    \
    /* Service registry and chat initialization */                                                                                         \
    X(LocatorCls, "dn5.n0")                                                                                                                \
    X(LocatorGetName, "c")                                                                                                                 \
    X(LocatorGetDesc, "(Ljava/lang/Class;)Ldn5/m;")                                                                                        \
    X(PrepareCls, "com.tencent.mm.pluginsdk.ui.tools.p0")                                                                                  \
    X(PrepareName, "a")                                                                                                                    \
    /* Images */                                                                                                                           \
    X(ImageServiceCls, "xt.i1")                                                                                                            \
    X(ImageSendName, "tk")                                                                                                                 \
    X(ImageSendDesc, "(Lwb0/l;)Lkotlinx/coroutines/flow/k;")                                                                               \
    X(ImageParamsCls, "wb0.l")                                                                                                             \
    X(ImageParamsCtorDesc, "(Ljava/lang/String;ILjava/lang/String;Ljava/lang/String;Lpb0/i0;)V")                                           \
    X(ImageParamsSourceName, "l")                                                                                                          \
    X(ImageContextCls, "pb0.i0")                                                                                                           \
    X(ImageContextKindName, "a")                                                                                                           \
    X(ImageContextCallbackName, "o")                                                                                                       \
    X(ImageContextCallbackDesc, "Lo61/l7;")                                                                                                \
    X(ImageCallbackCls, "o61.l7")                                                                                                          \
    /* Files, quotes and merged forwards */                                                                                                \
    X(AppMsgCls, "com.tencent.mm.pluginsdk.model.app.k0")                                                                                  \
    X(AppMsgAttachDirName, "k")                                                                                                            \
    X(AppMsgFreePathName, "f")                                                                                                             \
    X(AppMsgSendName, "N")                                                                                                                 \
    X(AppMsgSendDesc,                                                                                                                      \
      "(Loz0/r;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;[B)Landroid/util/Pair;")                            \
    X(ContentCls, "oz0.r")                                                                                                                 \
    X(ContentParseName, "v")                                                                                                               \
    X(ContentParseDesc, "(Ljava/lang/String;)Loz0/r;")                                                                                     \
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
    /* Native file task */                                                                                                                 \
    X(FileHolderCls, "iy5.w")                                                                                                              \
    X(FileLogicCls, "iy5.v")                                                                                                               \
    X(FileSingletonName, "a")                                                                                                              \
    X(FileParamsCls, "vu.a1")                                                                                                              \
    X(FileTitleName, "x")                                                                                                                  \
    X(FileSendName, "c")                                                                                                                   \
    X(FileSendDesc, "(Lvu/a1;)V")                                                                                                          \
    /* Video */                                                                                                                            \
    X(VideoServiceCls, "ng5.s")                                                                                                            \
    X(VideoSendName, "Yj")                                                                                                                 \
    X(VideoSendDesc, "(Llk0/a3;Ljava/lang/String;)Z")                                                                                      \
    X(VideoElementCls, "lk0.a3")                                                                                                           \
    X(VideoElementCtorDesc, "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;ZILlk0/x2;Lo61/l7;)V")                                 \
    X(VideoCrossCls, "lk0.x2")                                                                                                             \
    X(VideoCrossCtorDesc,                                                                                                                  \
      "(Lo61/j7;Lci5/as6;Ljava/lang/String;Lci5/dd7;Ljava/lang/String;Lci5/ct4;ZLlk0/v2;Ljava/lang/String;Laf5/f;ZZZLjava/lang/String;)V") \
    /* Voice */                                                                                                                            \
    X(VoiceLogicCls, "j91.e1")                                                                                                             \
    X(VoiceStartName, "h")                                                                                                                 \
    X(VoiceFinishName, "u")                                                                                                                \
    X(VoiceFinishDesc, "(Ljava/lang/String;IILcom/tencent/mm/storage/i9;Ljava/lang/String;)Z")                                             \
    X(VoicePathsCls, "et3.u0")                                                                                                             \
    X(VoicePathName, "Bk")                                                                                                                 \
    X(VoicePathDesc, "(Li06/x;Ljava/lang/String;ZZ)Ljava/lang/String;")                                                                    \
    X(VoiceKindCls, "i06.x")                                                                                                               \
    X(VoiceKindFieldName, "j")                                                                                                             \
    X(VoiceKindFieldDesc, "Li06/x;")                                                                                                       \
    X(VoiceSubCoreCls, "j91.w0")                                                                                                           \
    X(VoiceUploaderOfName, "Tj")                                                                                                           \
    X(VoiceUploaderOfDesc, "()Ljm/z0;")                                                                                                    \
    X(VoiceUploaderCls, "jm.z0")                                                                                                           \
    X(VoiceUploaderRunName, "e")                                                                                                           \
    /* Group management */                                                                                                                 \
    X(RoomKickCls, "bo.q")                                                                                                                 \
    X(RoomAdminAddCls, "bo.b")                                                                                                             \
    X(RoomAdminDelCls, "bo.f")                                                                                                             \
    X(RoomCgiBaseCls, "com.tencent.mm.modelbase.i")                                                                                        \
    X(RoomCgiReqName, "f")                                                                                                                 \
    X(RoomCgiReqDesc, "Lcom/tencent/mm/modelbase/o;")                                                                                      \
    X(RoomRunnerCls, "com.tencent.mm.modelbase.b3")                                                                                        \
    X(RoomRunnerName, "d")                                                                                                                 \
    X(RoomRunnerDesc, "(Lcom/tencent/mm/modelbase/o;Lcom/tencent/mm/modelbase/g3;Z)Lcom/tencent/mm/modelbase/o1;")                         \
    /* Pat (拍一拍) */                                                                                                                     \
    X(PatServiceCls, "s04.j")                                                                                                              \
    X(PatManagerCls, "r04.l")                                                                                                              \
    X(PatInsertName, "kk")                                                                                                                 \
    X(PatSceneCls, "u04.b")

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

const WxNames &WxNamesNewestBuiltin();
const WxNames *WxNamesByLabel(const char *label);
const char *WxKeyId(WxKey key);
int WxKeyByName(const char *id);
// Copies dotted class names in slash form (a/b/C) or as a JNI descriptor (La/b/C;).
const char *WxSlash(const char *dotted, char *out, size_t size);
const char *WxClassDesc(const char *dotted, char *out, size_t size);
} // namespace satori
