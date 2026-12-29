#pragma once
/*
 * ports/firefox/widget/dinoforge/nsClipboard.h
 *
 * DinoForgeOS Gecko nsClipboard implementation.
 * Supports UTF-8 text (`text/unicode`, `text/plain`, `text/plain;charset=utf-8`),
 * HTML (`text/html`), selection & global clipboards, and `sessiond` clipboard IPC sync
 * (when available) with clean in-process backing store fallback.
 */
#include <stddef.h>
#include <stdint.h>
#include <string>

namespace mozilla::widget::dinoforge {

enum class ClipboardKind : int32_t {
    Selection = 0,
    Global    = 1,
    Find      = 2,
};

class DinoforgeClipboard {
public:
    DinoforgeClipboard();

    bool SetText(const char* utf8, size_t len, ClipboardKind kind = ClipboardKind::Global);
    bool SetText(const std::string& utf8, ClipboardKind kind = ClipboardKind::Global) {
        return SetText(utf8.data(), utf8.size(), kind);
    }

    bool GetText(std::string& out_utf8, ClipboardKind kind = ClipboardKind::Global) const;
    bool SetHtml(const char* utf8, size_t len, ClipboardKind kind = ClipboardKind::Global);
    bool GetHtml(std::string& out_utf8, ClipboardKind kind = ClipboardKind::Global) const;

    bool HasText(ClipboardKind kind = ClipboardKind::Global) const noexcept;
    bool HasHtml(ClipboardKind kind = ClipboardKind::Global) const noexcept;
    bool HasMatchingFlavor(const char* mime_type, ClipboardKind kind = ClipboardKind::Global) const noexcept;

    void Clear(ClipboardKind kind = ClipboardKind::Global) noexcept;
    int32_t SequenceNumber(ClipboardKind kind = ClipboardKind::Global) const noexcept;
    bool SyncedWithWindowServer() const noexcept { return mSyncedIpc; }

private:
    struct Slot {
        std::string text;
        std::string html;
        int32_t     seq{0};
    };

    static size_t slot_index(ClipboardKind kind) noexcept;
    bool TryPublishIpc(const char* utf8, size_t len) noexcept;
    bool TryFetchIpc(std::string& out_utf8) const noexcept;

    Slot         mSlots[3];
    mutable bool mSyncedIpc{false};
};

} // namespace mozilla::widget::dinoforge

#ifdef MOZILLA_INTERNAL_API
#include "nsBaseClipboard.h"

namespace mozilla::widget {

class nsClipboard final : public nsBaseClipboard {
public:
    nsClipboard();
    nsresult Init();

protected:
    ~nsClipboard() override = default;

    NS_IMETHOD SetNativeClipboardData(nsITransferable* aTransferable,
                                      int32_t aWhichClipboard) override;
    NS_IMETHOD GetNativeClipboardData(nsITransferable* aTransferable,
                                      int32_t aWhichClipboard) override;
    nsresult EmptyNativeClipboardData(int32_t aWhichClipboard) override;
    mozilla::Result<int32_t, nsresult> GetNativeClipboardSequenceNumber(
        int32_t aWhichClipboard) override;
    mozilla::Result<bool, nsresult> HasNativeClipboardDataMatchingFlavors(
        const nsTArray<nsCString>& aFlavorList,
        int32_t aWhichClipboard) override;

private:
    dinoforge::DinoforgeClipboard mStore;
};

} // namespace mozilla::widget
#endif
