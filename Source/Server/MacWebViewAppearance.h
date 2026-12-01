#pragma once

#include <juce_gui_extra/juce_gui_extra.h>

namespace fiddle {

/// Configure a WebBrowserComponent's native macOS WKWebView so it does not
/// flash an opaque white background before HTML/CSS paints its first frame.
void configureDarkWebViewBackground(juce::WebBrowserComponent &browser);

} // namespace fiddle
