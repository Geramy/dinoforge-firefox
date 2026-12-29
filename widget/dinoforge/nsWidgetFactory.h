#pragma once
/*
 * ports/firefox/widget/dinoforge/nsWidgetFactory.h
 *
 * DinoForgeOS Gecko widget XPCOM module initialization and factory declarations.
 */
#ifdef MOZILLA_INTERNAL_API
#include "nscore.h"
#include "nsID.h"

class nsISupports;

nsresult nsAppShellConstructor(const nsIID& iid, void** result);
nsresult nsWidgetDinoforgeModuleCtor();
void nsWidgetDinoforgeModuleDtor();
#endif
