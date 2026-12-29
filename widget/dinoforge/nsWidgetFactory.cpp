/*
 * ports/firefox/widget/dinoforge/nsWidgetFactory.cpp
 *
 * XPCOM factory registration for DinoForgeOS native Gecko widget toolkit
 * (`--enable-default-toolkit=dinoforge-loom`, zero GTK3/X11/Wayland/DBus).
 */
#include "nsWidgetFactory.h"

#ifdef MOZILLA_INTERNAL_API
#include "mozilla/Components.h"
#include "mozilla/WidgetUtils.h"
#include "nsAppShell.h"
#include "nsAppShellSingleton.h"
#include "nsClipboard.h"
#include "nsLookAndFeel.h"
#include "nsScreenManager.h"
#include "nsWindow.h"
#include "nsIBidiKeyboard.h"
#include "nsWidgetsCID.h"
#include "GfxInfoBase.h"

using namespace mozilla;
using namespace mozilla::widget;

namespace {

class DinoforgeBidiKeyboard final : public nsIBidiKeyboard {
public:
    NS_DECL_ISUPPORTS
    NS_DECL_NSIBIDIKEYBOARD
private:
    ~DinoforgeBidiKeyboard() = default;
};

NS_IMPL_ISUPPORTS(DinoforgeBidiKeyboard, nsIBidiKeyboard)

NS_IMETHODIMP DinoforgeBidiKeyboard::Reset() { return NS_OK; }
NS_IMETHODIMP DinoforgeBidiKeyboard::IsLangRTL(bool* aIsRTL) {
    *aIsRTL = false;
    return NS_OK;
}
NS_IMETHODIMP DinoforgeBidiKeyboard::GetHaveBidiKeyboards(bool* aResult) {
    *aResult = false;
    return NS_OK;
}

} // namespace

already_AddRefed<nsIBidiKeyboard> nsIWidget::CreateBidiKeyboardInner() {
    return do_AddRef(new DinoforgeBidiKeyboard());
}

NS_IMPL_COMPONENT_FACTORY(nsIClipboard) {
    auto clipboard = MakeRefPtr<nsClipboard>();
    if (NS_FAILED(clipboard->Init())) {
        return nullptr;
    }
    return clipboard.forget().downcast<nsISupports>();
}

static mozilla::UniquePtr<DinoforgeScreenHelper> sScreenHelper;

nsresult nsWidgetDinoforgeModuleCtor() {
    sScreenHelper = MakeUnique<DinoforgeScreenHelper>();
    return nsAppShellInit();
}

void nsWidgetDinoforgeModuleDtor() {
    WidgetUtils::Shutdown();
    sScreenHelper.reset();
    nsLookAndFeel::Shutdown();
    nsAppShellShutdown();
}
#endif
