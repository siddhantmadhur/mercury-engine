// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#import <AppKit/AppKit.h>
#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>
#import <objc/runtime.h>

#include <cstdint>
#include <mutex>
#include <sstream>
#include <string>
#include <unordered_set>

#if defined(__has_include) && __has_include("version.h")
#include "version.h"
#endif

#ifndef MERCURY_VERSION_STRING
#define MERCURY_VERSION_STRING "1.0.0"
#endif
#ifndef MERCURY_VERSION_TAG
#define MERCURY_VERSION_TAG ""
#endif
#ifndef MERCURY_GIT_COMMIT
#define MERCURY_GIT_COMMIT ""
#endif
#ifndef MERCURY_BUILD_TYPE
#define MERCURY_BUILD_TYPE ""
#endif

namespace {

std::mutex g_macos_window_menu_mu;
std::unordered_set<std::string> g_macos_checked_window_titles;
IMP g_orig_menu_will_open_imp = nullptr;

void CleanAndCheckWindowSubmenu(NSMenu* submenu) {
  if (!submenu) return;
  SEL gpui_action_sel = sel_registerName("handleGPUIMenuItem:");

  // Snapshot current items so we can safely remove system-injected entries.
  NSArray<NSMenuItem*>* snapshot = [[submenu itemArray] copy];
  if (!snapshot) return;

  // Strip any macOS-injected item (Move & Resize, Full Screen Tile, Move to X,
  // Show Tab Bar, Merge All Windows, Bring All to Front, window list, etc.).
  NSMutableArray<NSMenuItem*>* kept =
      [NSMutableArray arrayWithCapacity:[snapshot count]];
  for (NSMenuItem* item in snapshot) {
    if (!item) continue;
    if ([item isSeparatorItem]) {
      [kept addObject:item];
      continue;
    }
    if ([item action] != gpui_action_sel) {
      [submenu removeItem:item];
    } else {
      [kept addObject:item];
    }
  }

  // Collapse leading, trailing, or consecutive separators left behind.
  bool prev_was_sep = true;
  NSMutableArray<NSMenuItem*>* final_items =
      [NSMutableArray arrayWithCapacity:[kept count]];
  for (NSMenuItem* item in kept) {
    if ([item isSeparatorItem]) {
      if (prev_was_sep) {
        [submenu removeItem:item];
      } else {
        [final_items addObject:item];
        prev_was_sep = true;
      }
    } else {
      [final_items addObject:item];
      prev_was_sep = false;
    }
  }
  while ([final_items count] > 0) {
    NSMenuItem* last = [final_items lastObject];
    if (![last isSeparatorItem]) break;
    [submenu removeItem:last];
    [final_items removeLastObject];
  }

  // Apply OBS-style native checkmarks (NSControlStateValueOn / Off).
  std::unordered_set<std::string> checked_copy;
  {
    std::lock_guard<std::mutex> lk(g_macos_window_menu_mu);
    checked_copy = g_macos_checked_window_titles;
  }
  for (NSMenuItem* item in final_items) {
    if ([item isSeparatorItem]) continue;
    NSString* title_ns = [item title];
    const char* utf8 = title_ns ? [title_ns UTF8String] : "";
    std::string title = utf8 ? utf8 : "";
    [item setState:(checked_copy.count(title) ? NSControlStateValueOn
                                              : NSControlStateValueOff)];
  }
}

void MercuryMenuWillOpen(id self, SEL cmd, NSMenu* menu) {
  if (g_orig_menu_will_open_imp) {
    reinterpret_cast<void (*)(id, SEL, NSMenu*)>(g_orig_menu_will_open_imp)(
        self, cmd, menu);
  }
  if (!menu) return;
  if ([[menu title] isEqualToString:@"Window"]) {
    CleanAndCheckWindowSubmenu(menu);
  }
}

void EnsureMacosWindowMenuHookInstalled() {
  static bool hooked = false;
  if (hooked) return;
  hooked = true;

  // Disable automatic macOS window tabbing items (Show Tab Bar, Merge All...).
  if ([NSWindow
          respondsToSelector:@selector(setAllowsAutomaticWindowTabbing:)]) {
    [NSWindow setAllowsAutomaticWindowTabbing:NO];
  }

  // Disable automatic Enter Full Screen injection into unrelated menus.
  [[NSUserDefaults standardUserDefaults]
      setBool:NO
       forKey:@"NSFullScreenMenuItemEverywhere"];

  // Wrap GPUIApplicationDelegate's `menuWillOpen:` so any late AppKit
  // injections into "Window" are stripped right before the menu opens.
  Class delegate_cls = objc_getClass("GPUIApplicationDelegate");
  if (delegate_cls) {
    Method m = class_getInstanceMethod(delegate_cls,
                                       sel_registerName("menuWillOpen:"));
    if (m) {
      g_orig_menu_will_open_imp = method_setImplementation(
          m, reinterpret_cast<IMP>(MercuryMenuWillOpen));
    }
  }
}

}  // namespace

extern "C" {

void mercury_macos_install_gpui_drag_fix(void) {
  static bool installed = false;
  if (installed) return;
  Class cls = objc_getClass("GPUIView");
  if (!cls) return;
  Method drag_method =
      class_getInstanceMethod(cls, sel_registerName("mouseDragged:"));
  if (!drag_method) return;
  IMP imp = method_getImplementation(drag_method);
  const char* types = method_getTypeEncoding(drag_method);
  class_addMethod(cls, sel_registerName("rightMouseDragged:"), imp, types);
  class_addMethod(cls, sel_registerName("otherMouseDragged:"), imp, types);
  installed = true;
}

void mercury_macos_set_cursor_locked(int locked) {
  static bool g_cursor_locked = false;
  const bool want = (locked != 0);
  if (want == g_cursor_locked) return;
  if (want) {
    CGAssociateMouseAndMouseCursorPosition(false);
    int32_t dx = 0, dy = 0;
    CGGetLastMouseDelta(&dx, &dy);  // flush stale delta
    [NSCursor hide];
    g_cursor_locked = true;
  } else {
    CGAssociateMouseAndMouseCursorPosition(true);
    [NSCursor unhide];
    g_cursor_locked = false;
  }
}

int mercury_macos_consume_cursor_delta(float* out_dx, float* out_dy) {
  if (out_dx) *out_dx = 0.0f;
  if (out_dy) *out_dy = 0.0f;
  int32_t dx = 0;
  int32_t dy = 0;
  CGGetLastMouseDelta(&dx, &dy);
  if (out_dx) *out_dx = static_cast<float>(dx);
  if (out_dy) *out_dy = static_cast<float>(dy);
  return 1;
}

void mercury_macos_sync_window_menu(const char* checked_titles_pipe) {
  @autoreleasepool {
    EnsureMacosWindowMenuHookInstalled();

    {
      std::unordered_set<std::string> next;
      if (checked_titles_pipe && checked_titles_pipe[0] != '\0') {
        std::stringstream ss(checked_titles_pipe);
        std::string tok;
        while (std::getline(ss, tok, '|')) {
          if (!tok.empty()) next.insert(tok);
        }
      }
      std::lock_guard<std::mutex> lk(g_macos_window_menu_mu);
      g_macos_checked_window_titles = std::move(next);
    }

    NSApplication* app = [NSApplication sharedApplication];
    if (!app) return;

    // Redirect AppKit's automatic Windows menu (Move & Resize, Move to
    // <Display>, Full Screen Tile, open window list) to a hidden unattached
    // NSMenu so our visible "Window" menu stays a clean OBS-style toggle list.
    static NSMenu* hidden_windows_menu = nil;
    if (!hidden_windows_menu) {
      hidden_windows_menu =
          [[NSMenu alloc] initWithTitle:@"_MercuryHiddenWindows"];
    }
    if (hidden_windows_menu) {
      [app setWindowsMenu:hidden_windows_menu];
    }

    NSMenu* main_menu = [app mainMenu];
    if (!main_menu) return;
    NSMenuItem* win_item = [main_menu itemWithTitle:@"Window"];
    if (!win_item) return;
    CleanAndCheckWindowSubmenu([win_item submenu]);
  }
}

void mercury_macos_show_about_panel(void) {
  @autoreleasepool {
    NSApplication* app = [NSApplication sharedApplication];
    if (!app) return;
    std::string ver_display = MERCURY_VERSION_STRING;
    const std::string tag = MERCURY_VERSION_TAG;
    if (!tag.empty() && tag != ver_display) {
      ver_display += " (" + tag + ")";
    }
    const std::string commit = MERCURY_GIT_COMMIT;
    const std::string build_type = MERCURY_BUILD_TYPE;
    std::string sub_ver = build_type;
    if (!commit.empty()) {
      if (!sub_ver.empty()) sub_ver += " · ";
      sub_ver += commit;
    }
    NSString* ver_ns =
        [NSString stringWithUTF8String:ver_display.c_str()] ?: @"";
    NSString* sub_ns = [NSString stringWithUTF8String:sub_ver.c_str()] ?: @"";
    NSDictionary<NSAboutPanelOptionKey, id>* opts = @{
      NSAboutPanelOptionApplicationName : @"Mercury Editor",
      NSAboutPanelOptionApplicationVersion : ver_ns,
      NSAboutPanelOptionVersion : sub_ns,
    };
    [app orderFrontStandardAboutPanelWithOptions:opts];
  }
}

}  // extern "C"
