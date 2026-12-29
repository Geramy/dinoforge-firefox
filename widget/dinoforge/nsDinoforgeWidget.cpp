/*
 * ports/firefox/widget/dinoforge/nsDinoforgeWidget.cpp
 *
 * Compatibility translation unit aggregating the modular DinoForgeOS widget sources
 * for legacy single-file build invocations. Modular builds (e.g. Gecko `moz.build`
 * and `build-widget-tests.sh`) compile each `.cpp` file directly instead.
 */
#include "CompositorWidgetDinoforge.cpp"
#include "nsWindow.cpp"
#include "nsScreenManager.cpp"
#include "nsClipboard.cpp"
#include "nsLookAndFeel.cpp"
