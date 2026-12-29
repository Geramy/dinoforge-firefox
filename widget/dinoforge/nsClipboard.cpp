/*
 * ports/firefox/widget/dinoforge/nsClipboard.cpp
 *
 * Implements DinoForgeOS UTF-8 clipboard (`text/unicode`, `text/plain`, `text/html`)
 * with `sessiond` clipboard socket sync (when present) and local slot fallback.
 */
#include "nsClipboard.h"

#include <cstring>

#if defined(__dinoforge__) && !defined(DF_STANDALONE_SHIM) && !defined(DF_HOST_TEST)
#include <dinoforge/abi.h>
#define DF_CLIP_USE_SYSCALLS 1
#endif

namespace mozilla::widget::dinoforge {

namespace {

#ifdef DF_CLIP_USE_SYSCALLS
constexpr const char kClipboardSockPath[] = "/run/loom-clipboard.sock";
constexpr uint32_t kClipboardMagic = 0x4446434Cu; /* "DFCL" */

struct ClipboardWirePacket {
    uint32_t magic;
    uint32_t op; /* 1 = set, 2 = get */
    uint32_t len;
    uint32_t _pad;
    char     utf8[496];
};
#endif

bool is_text_mime(const char* mime) noexcept {
    if (!mime) return false;
    return std::strcmp(mime, "text/unicode") == 0 ||
           std::strcmp(mime, "text/plain") == 0 ||
           std::strcmp(mime, "text/plain;charset=utf-8") == 0 ||
           std::strcmp(mime, "UTF8_STRING") == 0;
}

bool is_html_mime(const char* mime) noexcept {
    if (!mime) return false;
    return std::strcmp(mime, "text/html") == 0;
}

} // namespace

DinoforgeClipboard::DinoforgeClipboard() = default;

size_t DinoforgeClipboard::slot_index(ClipboardKind kind) noexcept {
    switch (kind) {
        case ClipboardKind::Selection: return 0u;
        case ClipboardKind::Global:    return 1u;
        case ClipboardKind::Find:      return 2u;
    }
    return 1u;
}

bool DinoforgeClipboard::TryPublishIpc(const char* utf8, size_t len) noexcept {
#ifdef DF_CLIP_USE_SYSCALLS
    const df_ssize_t sock = df_syscall6(DF_SYS_NET_SOCKET, DF_AF_UNIX, DF_SOCK_STREAM, 0, 0, 0, 0);
    if (sock < 0) return false;
    const df_ssize_t cr = df_syscall6(
        DF_SYS_NET_CONNECT,
        static_cast<uint64_t>(sock),
        reinterpret_cast<uint64_t>(kClipboardSockPath),
        sizeof(kClipboardSockPath) - 1u,
        0, 0, 0
    );
    if (cr != 0) {
        df_syscall6(DF_SYS_FS_CLOSE, static_cast<uint64_t>(sock), 0, 0, 0, 0, 0);
        return false;
    }
    ClipboardWirePacket pkt{};
    pkt.magic = kClipboardMagic;
    pkt.op = 1u;
    const size_t copy_n = (len < sizeof(pkt.utf8)) ? len : sizeof(pkt.utf8);
    pkt.len = static_cast<uint32_t>(copy_n);
    if (copy_n > 0u && utf8) {
        std::memcpy(pkt.utf8, utf8, copy_n);
    }
    const df_ssize_t wr = df_syscall6(
        DF_SYS_FS_WRITE,
        static_cast<uint64_t>(sock),
        reinterpret_cast<uint64_t>(&pkt),
        sizeof(pkt),
        0, 0, 0
    );
    df_syscall6(DF_SYS_FS_CLOSE, static_cast<uint64_t>(sock), 0, 0, 0, 0, 0);
    mSyncedIpc = (wr == static_cast<df_ssize_t>(sizeof(pkt)));
    return mSyncedIpc;
#else
    (void)utf8;
    (void)len;
    return false;
#endif
}

bool DinoforgeClipboard::TryFetchIpc(std::string& out_utf8) const noexcept {
#ifdef DF_CLIP_USE_SYSCALLS
    const df_ssize_t sock = df_syscall6(DF_SYS_NET_SOCKET, DF_AF_UNIX, DF_SOCK_STREAM, 0, 0, 0, 0);
    if (sock < 0) return false;
    const df_ssize_t cr = df_syscall6(
        DF_SYS_NET_CONNECT,
        static_cast<uint64_t>(sock),
        reinterpret_cast<uint64_t>(kClipboardSockPath),
        sizeof(kClipboardSockPath) - 1u,
        0, 0, 0
    );
    if (cr != 0) {
        df_syscall6(DF_SYS_FS_CLOSE, static_cast<uint64_t>(sock), 0, 0, 0, 0, 0);
        return false;
    }
    ClipboardWirePacket pkt{};
    pkt.magic = kClipboardMagic;
    pkt.op = 2u;
    df_syscall6(DF_SYS_FS_WRITE, static_cast<uint64_t>(sock), reinterpret_cast<uint64_t>(&pkt), sizeof(pkt), 0, 0, 0);
    ClipboardWirePacket reply{};
    const df_ssize_t rd = df_syscall6(DF_SYS_FS_READ, static_cast<uint64_t>(sock), reinterpret_cast<uint64_t>(&reply), sizeof(reply), 0, 0, 0);
    df_syscall6(DF_SYS_FS_CLOSE, static_cast<uint64_t>(sock), 0, 0, 0, 0, 0);
    if (rd == static_cast<df_ssize_t>(sizeof(reply)) && reply.magic == kClipboardMagic && reply.len <= sizeof(reply.utf8)) {
        out_utf8.assign(reply.utf8, reply.len);
        mSyncedIpc = true;
        return true;
    }
    return false;
#else
    (void)out_utf8;
    return false;
#endif
}

bool DinoforgeClipboard::SetText(const char* utf8, size_t len, ClipboardKind kind) {
    if (!utf8 && len > 0u) return false;
    Slot& s = mSlots[slot_index(kind)];
    s.text.assign(utf8 ? utf8 : "", len);
    s.seq++;
    if (kind == ClipboardKind::Global) {
        (void)TryPublishIpc(s.text.data(), s.text.size());
    }
    return true;
}

bool DinoforgeClipboard::GetText(std::string& out_utf8, ClipboardKind kind) const {
    if (kind == ClipboardKind::Global) {
        std::string ipc_text;
        if (TryFetchIpc(ipc_text)) {
            out_utf8 = ipc_text;
            return !out_utf8.empty();
        }
    }
    const Slot& s = mSlots[slot_index(kind)];
    out_utf8 = s.text;
    return !out_utf8.empty();
}

bool DinoforgeClipboard::SetHtml(const char* utf8, size_t len, ClipboardKind kind) {
    if (!utf8 && len > 0u) return false;
    Slot& s = mSlots[slot_index(kind)];
    s.html.assign(utf8 ? utf8 : "", len);
    s.seq++;
    return true;
}

bool DinoforgeClipboard::GetHtml(std::string& out_utf8, ClipboardKind kind) const {
    const Slot& s = mSlots[slot_index(kind)];
    out_utf8 = s.html;
    return !out_utf8.empty();
}

bool DinoforgeClipboard::HasText(ClipboardKind kind) const noexcept {
    return !mSlots[slot_index(kind)].text.empty();
}

bool DinoforgeClipboard::HasHtml(ClipboardKind kind) const noexcept {
    return !mSlots[slot_index(kind)].html.empty();
}

bool DinoforgeClipboard::HasMatchingFlavor(const char* mime_type, ClipboardKind kind) const noexcept {
    if (is_text_mime(mime_type)) return HasText(kind);
    if (is_html_mime(mime_type)) return HasHtml(kind);
    return false;
}

void DinoforgeClipboard::Clear(ClipboardKind kind) noexcept {
    Slot& s = mSlots[slot_index(kind)];
    s.text.clear();
    s.html.clear();
    s.seq++;
}

int32_t DinoforgeClipboard::SequenceNumber(ClipboardKind kind) const noexcept {
    return mSlots[slot_index(kind)].seq;
}

} // namespace mozilla::widget::dinoforge

#ifdef MOZILLA_INTERNAL_API
#include "nsCOMPtr.h"
#include "nsComponentManagerUtils.h"
#include "nsISupportsPrimitives.h"
#include "nsReadableUtils.h"
#include "nsString.h"

namespace mozilla::widget {

namespace {

dinoforge::ClipboardKind to_df_kind(int32_t which) noexcept {
    if (which == nsIClipboard::kSelectionClipboard) return dinoforge::ClipboardKind::Selection;
    if (which == nsIClipboard::kFindClipboard) return dinoforge::ClipboardKind::Find;
    return dinoforge::ClipboardKind::Global;
}

} // namespace

NS_IMPL_ISUPPORTS_INHERITED0(nsClipboard, nsBaseClipboard)

nsClipboard::nsClipboard()
    : nsBaseClipboard(mozilla::dom::ClipboardCapabilities(
          true /* supportsSelectionClipboard */,
          true /* supportsFindClipboard */,
          true /* supportsSelectionCache */)) {}

nsresult nsClipboard::Init() {
    return NS_OK;
}

NS_IMETHODIMP nsClipboard::SetNativeClipboardData(nsITransferable* aTransferable,
                                                  int32_t aWhichClipboard) {
    MOZ_DIAGNOSTIC_ASSERT(aTransferable);
    MOZ_DIAGNOSTIC_ASSERT(nsIClipboard::IsClipboardTypeSupported(aWhichClipboard));

    const auto kind = to_df_kind(aWhichClipboard);
    mStore.Clear(kind);

    nsTArray<nsCString> flavors;
    nsresult rv = aTransferable->FlavorsTransferableCanExport(flavors);
    if (NS_FAILED(rv)) return rv;

    for (const auto& flavor : flavors) {
        const bool isText = flavor.EqualsLiteral(kTextMime) ||
                            flavor.EqualsLiteral("text/plain") ||
                            flavor.EqualsLiteral("text/plain;charset=utf-8");
        const bool isHtml = flavor.EqualsLiteral(kHTMLMime);
        if (!isText && !isHtml) continue;

        nsCOMPtr<nsISupports> data;
        rv = aTransferable->GetTransferData(flavor.get(), getter_AddRefs(data));
        if (NS_FAILED(rv)) continue;

        nsCOMPtr<nsISupportsString> wideString = do_QueryInterface(data);
        if (!wideString) continue;

        nsAutoString utf16;
        wideString->GetData(utf16);
        NS_ConvertUTF16toUTF8 utf8(utf16);
        if (isText) {
            mStore.SetText(utf8.get(), utf8.Length(), kind);
        } else {
            mStore.SetHtml(utf8.get(), utf8.Length(), kind);
        }
    }
    return NS_OK;
}

NS_IMETHODIMP nsClipboard::GetNativeClipboardData(nsITransferable* aTransferable,
                                                  int32_t aWhichClipboard) {
    MOZ_DIAGNOSTIC_ASSERT(aTransferable);
    MOZ_DIAGNOSTIC_ASSERT(nsIClipboard::IsClipboardTypeSupported(aWhichClipboard));

    const auto kind = to_df_kind(aWhichClipboard);
    nsTArray<nsCString> flavors;
    nsresult rv = aTransferable->FlavorsTransferableCanImport(flavors);
    if (NS_FAILED(rv)) return NS_ERROR_FAILURE;

    for (const auto& flavor : flavors) {
        const bool isText = flavor.EqualsLiteral(kTextMime) ||
                            flavor.EqualsLiteral("text/plain") ||
                            flavor.EqualsLiteral("text/plain;charset=utf-8");
        const bool isHtml = flavor.EqualsLiteral(kHTMLMime);
        if (!isText && !isHtml) continue;

        std::string utf8;
        const bool ok = isText ? mStore.GetText(utf8, kind) : mStore.GetHtml(utf8, kind);
        if (!ok) continue;

        nsCOMPtr<nsISupportsString> dataWrapper =
            do_CreateInstance(NS_SUPPORTS_STRING_CONTRACTID, &rv);
        if (NS_FAILED(rv) || !dataWrapper) continue;

        NS_ConvertUTF8toUTF16 utf16(utf8.data(), utf8.size());
        rv = dataWrapper->SetData(utf16);
        if (NS_FAILED(rv)) continue;

        nsCOMPtr<nsISupports> genericWrapper = do_QueryInterface(dataWrapper);
        rv = aTransferable->SetTransferData(flavor.get(), genericWrapper);
        if (NS_SUCCEEDED(rv)) break;
    }
    return NS_OK;
}

nsresult nsClipboard::EmptyNativeClipboardData(int32_t aWhichClipboard) {
    mStore.Clear(to_df_kind(aWhichClipboard));
    return NS_OK;
}

mozilla::Result<int32_t, nsresult>
nsClipboard::GetNativeClipboardSequenceNumber(int32_t aWhichClipboard) {
    return mStore.SequenceNumber(to_df_kind(aWhichClipboard));
}

mozilla::Result<bool, nsresult>
nsClipboard::HasNativeClipboardDataMatchingFlavors(
    const nsTArray<nsCString>& aFlavorList, int32_t aWhichClipboard) {
    const auto kind = to_df_kind(aWhichClipboard);
    for (const auto& flavor : aFlavorList) {
        if (mStore.HasMatchingFlavor(flavor.get(), kind)) {
            return true;
        }
    }
    return false;
}

} // namespace mozilla::widget
#endif
