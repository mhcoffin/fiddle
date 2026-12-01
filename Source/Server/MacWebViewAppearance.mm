#include "MacWebViewAppearance.h"

#import <AppKit/AppKit.h>
#import <WebKit/WebKit.h>

namespace fiddle {

namespace {

void configureWebViewInHierarchy(NSView *view, NSColor *darkColor) {
  if (view == nil)
    return;
  if ([view isKindOfClass:[WKWebView class]]) {
    auto *wk = static_cast<WKWebView *>(view);
    @try {
      [wk setValue:@NO forKey:@"drawsBackground"];
    } @catch (NSException *) {
    }
    if (@available(macOS 12.0, *)) {
      wk.underPageBackgroundColor = darkColor;
    }
    return;
  }
  for (NSView *subview in [view subviews])
    configureWebViewInHierarchy(subview, darkColor);
}

} // namespace

void configureDarkWebViewBackground(juce::WebBrowserComponent &browser) {
  NSColor *darkColor = [NSColor colorWithSRGBRed:2.0 / 255.0
                                           green:6.0 / 255.0
                                            blue:23.0 / 255.0
                                           alpha:1.0];
  for (int i = 0; i < browser.getNumChildComponents(); ++i) {
    if (auto *nsViewComp =
            dynamic_cast<juce::NSViewComponent *>(browser.getChildComponent(i))) {
      configureWebViewInHierarchy(static_cast<NSView *>(nsViewComp->getView()),
                                  darkColor);
    }
  }
}

} // namespace fiddle
