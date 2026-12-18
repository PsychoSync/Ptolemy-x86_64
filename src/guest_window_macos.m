/* SPDX-License-Identifier: GPL-2.0-or-later */
/* The window that shows the guest: its menus (Machine, Media, View), pause, and the button that captures the mouse. */
#import "pt_localization.h"
#import "guest_window_macos.h"
#include "audio.h"
@interface PTGuestWindow () <NSMenuDelegate>
@end
@implementation PTGuestWindow {
    __weak id<PTGuestWindowActions> _actions;
    PTDisplayView *_displayView;
    NSMenu *_machineMenu, *_mediaMenu, *_viewMenu;
    NSButton *_captureButton;
    NSPanel *_speedPanel;
    NSSlider *_speedSlider;
    NSTextField *_speedValue, *_speedHint;
    NSArray<NSNumber *> *_speedPercents; /* PT_CPU_STEPS: the launcher's steps (real processors, 100 this Mac), or nil */
    NSArray<NSString *> *_speedNames;
    NSMenuItem *_pauseItem, *_captureItem;
    NSString *_baseTitle;
    BOOL _paused, _stopped;
    unsigned _fullScreenRetries;
    id _commandObserver, _revealMonitor, _screenObserver;
    NSScreen *_moveTo; /* View > Move to Other Display from full screen: the display, once out of full screen */
    NSUInteger _displays;
    NSMenu *_recentMenu, *_soundMenu;
    int _volume; /* View > Sound: percent; the guest's sound plays at it unless muted */
    BOOL _muted;
    BOOL _menuReveal;
    NSView *_hint;
}
@synthesize displayView = _displayView, machineMenu = _machineMenu, mediaMenu = _mediaMenu, viewMenu = _viewMenu;
- (NSMenuItem *)item:(NSString *)name selector:(SEL)selector menu:(NSMenu *)menu tag:(NSInteger)tag {
    NSMenuItem *item = [[NSMenuItem alloc] initWithTitle:name action:selector keyEquivalent:@""];
    item.target = self;
    item.tag = tag;
    [menu addItem:item];
    return item;
}
- (instancetype)initWithTitle:(NSString *)title input:(PtInputSink)sink actions:(id<PTGuestWindowActions>)actions {
    NSWindow *window =
            [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 1024, 768)
                                        styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                                                  NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable
                                          backing:NSBackingStoreBuffered
                                            defer:NO];
    if ((self = [super initWithWindow:window])) {
        _actions = actions;
        _baseTitle = [title copy];
        window.title = title;
        window.delegate = self;
        window.releasedWhenClosed = NO;
        window.contentMinSize = NSMakeSize(320, 200);
        window.collectionBehavior |= NSWindowCollectionBehaviorFullScreenPrimary;
        _displayView = [[PTDisplayView alloc] initWithFrame:window.contentView.bounds eventSink:sink];
        window.contentView = _displayView;
        _captureButton = [NSButton buttonWithTitle:PTL(@"Capture Mouse") target:self action:@selector(capture:)];
        _captureButton.bezelStyle = NSBezelStyleRounded;
        _captureButton.hidden = YES;
        _captureButton.translatesAutoresizingMaskIntoConstraints = NO;
        [_displayView addSubview:_captureButton];
        [NSLayoutConstraint activateConstraints:@[
            [_captureButton.trailingAnchor constraintEqualToAnchor:_displayView.trailingAnchor constant:-16],
            [_captureButton.topAnchor constraintEqualToAnchor:_displayView.topAnchor constant:16]
        ]];
        __weak PTGuestWindow *weakSelf = self;
        _displayView.viewportChanged = ^(CAMetalLayer *layer, CGSize points, CGFloat scale, BOOL fs) {
            PTGuestWindow *owner = weakSelf;
            if (owner)
                [owner->_actions resizeGuestLayer:layer points:points scale:scale fullscreen:fs];
        };
        _displayView.filesDropped = ^(NSArray<NSURL *> *files) {
            PTGuestWindow *owner = weakSelf;
            if (owner)
                [owner->_actions dropFiles:files];
        };
        /* Mac text goes to the guest only while this window is key and the pointer is over it. */
        [_displayView addTrackingArea:[[NSTrackingArea alloc]
                                              initWithRect:NSZeroRect
                                                   options:NSTrackingMouseEnteredAndExited |
                                                           NSTrackingActiveInKeyWindow | NSTrackingInVisibleRect
                                                     owner:self
                                                  userInfo:nil]];
        if (_displayView.inputPolicyEnabled) {
            window.acceptsMouseMovedEvents = YES;
            /* No tooltip over the image: it came up whenever the pointer rested on the guest (GitHub report); the
             * shortcuts are in the View menu, the release key in the title while the mouse is captured. */
            _displayView.captureChanged = ^(BOOL captured) {
                PTGuestWindow *owner = weakSelf;
                if (!owner)
                    return;
                owner.window.title =
                        captured ? [owner->_baseTitle stringByAppendingString:PTL(@" — Mouse captured (⌃⌘Esc to release)")]
                                 : owner->_baseTitle;
                owner->_captureItem.title = captured ? PTL(@"Release Mouse (Ctrl+Cmd+Escape)") : PTL(@"Capture Mouse");
                owner->_captureItem.state = captured ? NSControlStateValueOn : NSControlStateValueOff;
            };
        }
        _machineMenu = [[NSMenu alloc] initWithTitle:PTL(@"Machine")];
        _pauseItem = [self item:PTL(@"Pause") selector:@selector(pause:) menu:_machineMenu tag:0];
        [self item:PTL(@"CPU Speed…") selector:@selector(showSpeed:) menu:_machineMenu tag:0];
        [self item:PTL(@"Restart") selector:@selector(reset:) menu:_machineMenu tag:0];
        NSMenuItem *force = [self item:PTL(@"Force Restart")
                              selector:@selector(force:)
                                  menu:_machineMenu
                                   tag:1]; /* Option */
        force.keyEquivalentModifierMask = NSEventModifierFlagOption;
        force.alternate = YES;
        [self item:PTL(@"Shut Down") selector:@selector(shutdown:) menu:_machineMenu tag:0];
        force = [self item:PTL(@"Force Shut Down") selector:@selector(force:) menu:_machineMenu tag:0];
        force.keyEquivalentModifierMask = NSEventModifierFlagOption;
        force.alternate = YES;
        [self item:[NSString stringWithFormat:PTL(@"Force Quit in %@…"), PTGuestName()] selector:@selector(forceQuit:) menu:_machineMenu tag:0];
        _mediaMenu = [[NSMenu alloc] initWithTitle:PTL(@"Media")];
        [self item:PTL(@"Insert Disk Image…") selector:@selector(insert:) menu:_mediaMenu tag:0];
        [self item:PTL(@"Insert External Disk (Experimental)…") selector:@selector(insertDisk:) menu:_mediaMenu tag:0];
        /* the images given lately, kept for the launcher and every machine (PTRecentImages) */
        _recentMenu = [[NSMenu alloc] initWithTitle:PTL(@"Recent Disk Images")];
        _recentMenu.delegate = self;
        [_mediaMenu addItemWithTitle:PTL(@"Recent Disk Images") action:NULL keyEquivalent:@""].submenu = _recentMenu;
        [self item:PTL(@"Eject CD/DVD") selector:@selector(eject:) menu:_mediaMenu tag:0];
        [self item:PTL(@"Eject Disk Image") selector:@selector(eject:) menu:_mediaMenu tag:1];
        [self item:[NSString stringWithFormat:PTL(@"Send Files to %@…"), PTGuestName()] selector:@selector(files:) menu:_mediaMenu tag:0];
        [self item:[NSString stringWithFormat:PTL(@"Get Files from %@…"), PTGuestName()] selector:@selector(export:) menu:_mediaMenu tag:0];
        _viewMenu = [[NSMenu alloc] initWithTitle:PTL(@"View")];
        NSMenuItem *fullscreen = [self item:PTL(@"Full Screen") selector:@selector(fullscreen:) menu:_viewMenu tag:0];
        fullscreen.keyEquivalent = @"f";
        fullscreen.keyEquivalentModifierMask =
                NSEventModifierFlagControl |
                NSEventModifierFlagCommand; /* the way out: full screen hides the Mac menu bar */
        _captureItem = [self
                    item:_displayView.inputPolicyEnabled ? PTL(@"Capture Mouse") : PTL(@"Capture Mouse (Ctrl+Option to release)")
                selector:@selector(capture:)
                    menu:_viewMenu
                     tag:0];
        if (_displayView.inputPolicyEnabled) {
            _captureItem.keyEquivalent = @"g";
            _captureItem.keyEquivalentModifierMask = NSEventModifierFlagControl | NSEventModifierFlagCommand;
        }
        [self item:PTL(@"Fit") selector:@selector(scaling:) menu:_viewMenu tag:0];
        [self item:PTL(@"Integer Scale") selector:@selector(scaling:) menu:_viewMenu tag:1];
        [self item:PTL(@"Stretch") selector:@selector(scaling:) menu:_viewMenu tag:2];
        [self item:PTL(@"MetalFX Upscaling") selector:@selector(upscale:) menu:_viewMenu tag:0].state =
                [actions guestUpscale:NO] ? NSControlStateValueOn : NSControlStateValueOff;
        NSInteger v5 = [actions guestVoodoo5Screen:NO];
        if (v5 >= 0) { /* Mac OS 9 with both cards: its second screen */
            NSMenuItem *screen = [self item:PTL(@"Voodoo5 Screen") selector:@selector(voodoo5Screen:) menu:_viewMenu tag:0];
            screen.state = v5 ? NSControlStateValueOn : NSControlStateValueOff;
            screen.keyEquivalent = @"5";
            screen.keyEquivalentModifierMask = NSEventModifierFlagControl | NSEventModifierFlagCommand;
        }
        [self item:PTL(@"Move to Other Display") selector:@selector(moveDisplay:) menu:_viewMenu tag:0];
        [_viewMenu addItem:[NSMenuItem separatorItem]];
        NSMenuItem *shot = [self item:PTL(@"Take Screenshot") selector:@selector(screenshot:) menu:_viewMenu tag:0];
        shot.keyEquivalent = @"s";
        shot.keyEquivalentModifierMask = NSEventModifierFlagControl | NSEventModifierFlagCommand;
        /* View > Sound: the guest's volume on the Mac and Mute (owner 6.12: in full screen there was no way to quiet it) */
        _volume = 100;
        _soundMenu = [[NSMenu alloc] initWithTitle:PTL(@"Sound")];
        [self item:PTL(@"Mute") selector:@selector(sound:) menu:_soundMenu tag:0];
        [_soundMenu addItem:[NSMenuItem separatorItem]];
        for (int v = 100; v >= 25; v -= 25)
            [self item:[NSString stringWithFormat:PTL(@"Volume %d%%"), v] selector:@selector(sound:) menu:_soundMenu tag:v];
        [_viewMenu addItemWithTitle:PTL(@"Sound") action:NULL keyEquivalent:@""].submenu = _soundMenu;
        [self showSound];
        /* A display connected while the machine runs: a note where the command is (owner 6.12). */
        _displays = NSScreen.screens.count;
        _screenObserver = [[NSNotificationCenter defaultCenter]
                addObserverForName:NSApplicationDidChangeScreenParametersNotification
                            object:nil
                             queue:NSOperationQueue.mainQueue
                        usingBlock:^(NSNotification *n) {
                            (void)n;
                            [weakSelf screensChanged];
                        }];
        /* Ptolemy's window offers this machine's commands in its Machine menu while it runs (owner 6.12: in full screen
         * on its own desktop the menu bar is the guest's); they come as a distributed notification for this process. */
        _commandObserver = [[NSDistributedNotificationCenter defaultCenter]
                addObserverForName:@"org.ptolemy.machine"
                            object:[NSString stringWithFormat:@"%d", (int)getpid()]
                             queue:NSOperationQueue.mainQueue
                        usingBlock:^(NSNotification *n) {
                            [weakSelf launcherCommand:n.userInfo];
                        }];
        /* Option at the top edge in full screen shows the Mac's menu bar (owner 6.12); without it the edge is the guest's. */
        _revealMonitor = [NSEvent addLocalMonitorForEventsMatchingMask:NSEventMaskFlagsChanged | NSEventMaskMouseMoved
                                                               handler:^NSEvent *(NSEvent *e) {
                                                                   [weakSelf menuReveal:e];
                                                                   return e;
                                                               }];
        [window center];
        /* Restart: the previous process handed over its frame; used once, the next restart sets it again. */
        const char *frame = getenv("PT_WINDOW_FRAME");
        if (frame) {
            NSRect r = NSRectFromString(@(frame));
            if (!NSIsEmptyRect(r))
                [window setFrame:r display:NO];
            unsetenv("PT_WINDOW_FRAME");
        }
    }
    return self;
}
- (void)showWindow:(id)sender {
    [super showWindow:sender];
    [self.window makeFirstResponder:_displayView];
}
- (void)adjustSpeed:(id)sender {
    NSUInteger n = _speedPercents.count;
    unsigned wanted = sender != _speedSlider ? (sender ? 100 : 0)
                      : n ? [_speedPercents[(NSUInteger)(_speedSlider.doubleValue + 0.5)] unsignedIntValue]
                          : (unsigned)(_speedSlider.doubleValue + 0.5);
    unsigned value = [_actions guestCPUSpeed:wanted];
    NSUInteger at = 0; /* the step at or above the speed in force: a script's percentage may lie between two */
    while (at + 1 < n && [_speedPercents[at] unsignedIntValue] < value)
        at++;
    _speedSlider.doubleValue = n ? (double)at : value;
    _speedValue.stringValue = [NSString stringWithFormat:@"%u%%", value];
    _speedHint.stringValue = n ? _speedNames[at] : value >= 100 ? PTL(@"100% is unrestricted.") : @"";
}
- (void)showSpeed:(id)sender {
    (void)sender;
    if (_stopped)
        return;
    [_displayView setRelativeCapture:NO];
    if (!_speedPanel) {
        _speedPanel = [[NSPanel alloc] initWithContentRect:NSMakeRect(0, 0, 314, 114)
                                                styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                                                          NSWindowStyleMaskUtilityWindow
                                                  backing:NSBackingStoreBuffered
                                                    defer:NO];
        _speedPanel.title = PTL(@"CPU Speed");
        _speedPanel.floatingPanel = YES;
        _speedPanel.becomesKeyOnlyIfNeeded = YES;
        _speedPanel.releasedWhenClosed = NO;
        _speedPanel.collectionBehavior = NSWindowCollectionBehaviorFullScreenAuxiliary |
                                         NSWindowCollectionBehaviorMoveToActiveSpace;
        const char *steps = getenv("PT_CPU_STEPS"); /* "percent:processor|...", from the launcher (cpuSpeedSteps) */
        NSMutableArray<NSNumber *> *percents = [NSMutableArray array];
        NSMutableArray<NSString *> *names = [NSMutableArray array];
        for (NSString *s in steps ? [@(steps) componentsSeparatedByString:@"|"] : @[]) {
            NSRange colon = [s rangeOfString:@":"];
            if (colon.location == NSNotFound || s.intValue < 1 || s.intValue > 100)
                continue;
            [percents addObject:@(s.intValue)];
            [names addObject:[s substringFromIndex:colon.location + 1]];
        }
        _speedPercents = percents.count > 1 ? percents : nil;
        _speedNames = names;
        _speedSlider = _speedPercents ? [NSSlider sliderWithValue:0 minValue:0 maxValue:(double)(percents.count - 1)
                                                           target:self action:@selector(adjustSpeed:)]
                                      : [NSSlider sliderWithValue:100 minValue:1 maxValue:100 target:self action:@selector(adjustSpeed:)];
        if (_speedPercents) {
            _speedSlider.numberOfTickMarks = (NSInteger)percents.count;
            _speedSlider.allowsTickMarkValuesOnly = YES;
        }
        _speedSlider.frame = NSMakeRect(18, 64, 220, 28);
        _speedSlider.continuous = YES;
        [_speedSlider setAccessibilityLabel:PTL(@"CPU Speed")];
        _speedValue = [NSTextField labelWithString:@""];
        _speedValue.font = [NSFont monospacedDigitSystemFontOfSize:15 weight:NSFontWeightMedium];
        _speedValue.frame = NSMakeRect(244, 66, 56, 24);
        NSButton *reset = [NSButton buttonWithTitle:PTL(@"Full Speed") target:self action:@selector(adjustSpeed:)];
        reset.frame = NSMakeRect(190, 12, 111, 32);
        _speedHint = [NSTextField labelWithString:PTL(@"100% is unrestricted.")];
        _speedHint.frame = NSMakeRect(20, 16, 164, 20);
        for (NSView *v in @[_speedSlider, _speedValue, reset, _speedHint])
            [_speedPanel.contentView addSubview:v];
        [_speedPanel center];
    }
    [self adjustSpeed:nil];
    [_speedPanel orderFront:nil];
}
- (void)pause:(id)sender {
    (void)sender;
    [_actions pauseGuest:!_paused];
}
- (void)setGuestPaused:(BOOL)paused {
    _paused = paused;
    _pauseItem.title = paused ? PTL(@"Resume") : PTL(@"Pause");
    if (paused)
        [_displayView setRelativeCapture:NO];
}
- (void)reset:(id)sender {
    (void)sender;
    [_displayView setRelativeCapture:NO];
    [_actions resetGuest];
}
- (void)shutdown:(id)sender {
    (void)sender;
    [_displayView setRelativeCapture:NO];
    [_actions shutdownGuest];
}
- (void)force:(NSMenuItem *)sender {
    [_displayView setRelativeCapture:NO];
    [_actions forceStopGuest:sender.tag == 1];
}
/* Option-Command-Esc opens the Mac's own Force Quit window, so the menu sends it to the guest: Left GUI, Left Alt,
 * Escape. */
- (void)forceQuit:(id)sender {
    (void)sender;
    static const unsigned chord[] = {227, 226, 41};
    [_displayView sendChord:chord count:3];
}
- (void)setGuestActivity:(NSString *)activity {
    self.window.title = activity ? [NSString stringWithFormat:@"%@ — %@", _baseTitle, activity] : _baseTitle;
}
- (void)insert:(id)sender {
    (void)sender;
    [_actions chooseMediaImage];
}
- (void)insertDisk:(id)sender {
    (void)sender;
    [_actions chooseExternalDisk];
}
- (void)eject:(NSMenuItem *)sender {
    [_actions ejectMedia:sender.tag];
}
- (void)files:(id)sender {
    (void)sender;
    NSOpenPanel *panel = [NSOpenPanel openPanel];
    panel.allowsMultipleSelection = YES;
    panel.canChooseDirectories = YES;
    [panel beginSheetModalForWindow:self.window
                  completionHandler:^(NSModalResponse response) {
                      if (response == NSModalResponseOK)
                          [self->_actions exchangeFiles:panel.URLs];
                  }];
}
- (void)export:(id)sender {
    (void)sender;
    [_actions exportExchangeFiles];
}
- (void)fullscreen:(id)sender {
    [self.window toggleFullScreen:sender];
}
- (void)capture:(id)sender {
    (void)sender;
    /* A menu key equivalent must not capture an inactive or modal window. */
    if (_displayView.inputPolicyEnabled &&
        (!NSApp.isActive || !self.window.isKeyWindow || self.window.attachedSheet || NSApp.modalWindow))
        return;
    if (_displayView.inputPolicyEnabled && NSApp.currentEvent.type == NSEventTypeKeyDown &&
        NSApp.currentEvent.isARepeat)
        return;
    [_displayView setRelativeCapture:_displayView.inputPolicyEnabled ? !_displayView.isRelativeCaptured : YES];
}
- (void)scaling:(NSMenuItem *)sender {
    if (sender.tag >= 0 && sender.tag < 3)
        [_actions setGuestScaling:sender.tag];
}
- (void)upscale:(NSMenuItem *)sender {
    sender.state = [_actions guestUpscale:YES] ? NSControlStateValueOn : NSControlStateValueOff;
}
- (void)voodoo5Screen:(NSMenuItem *)sender {
    sender.state = [_actions guestVoodoo5Screen:YES] > 0 ? NSControlStateValueOn : NSControlStateValueOff;
}
- (BOOL)windowShouldClose:(NSWindow *)sender {
    (void)sender;
    if (_stopped)
        return YES;
    [self shutdown:nil];
    return NO;
}
- (void)clipboardToGuest {
    NSPoint p = [_displayView convertPoint:self.window.mouseLocationOutsideOfEventStream fromView:nil];
    if (!_stopped && self.window.isKeyWindow && NSPointInRect(p, _displayView.bounds))
        [_actions guestWindowFocused:YES];
}
- (void)mouseEntered:(NSEvent *)event {
    (void)event;
    [self clipboardToGuest];
}
- (void)windowDidBecomeKey:(NSNotification *)note {
    (void)note;
    [self.window makeFirstResponder:_displayView]; /* keys, Esc included, go to the guest */
    [self clipboardToGuest];
}
- (void)windowDidResignKey:(NSNotification *)note {
    (void)note;
    if (!_stopped)
        [_actions guestWindowFocused:NO];
}
/* The commands of Ptolemy's Machine menu for this machine (product/PtolemyApp.swift, machineCommand). */
- (void)launcherCommand:(NSDictionary *)info {
    NSString *c = info[@"command"];
    NSArray *paths = info[@"paths"];
    if (_stopped || ![c isKindOfClass:NSString.class])
        return;
    if (![paths isKindOfClass:NSArray.class])
        paths = @[];
    if ([c isEqual:@"show"] || [c isEqual:@"export"] || [c isEqual:@"cpu-speed"]) {
        [NSApp activateIgnoringOtherApps:YES];
        [self.window makeKeyAndOrderFront:nil];
    }
    if ([c isEqual:@"pause"])
        [self pause:nil];
    else if ([c isEqual:@"cpu-speed"])
        [self showSpeed:nil];
    else if ([c isEqual:@"reset"])
        [self reset:nil];
    else if ([c isEqual:@"shutdown"])
        [self shutdown:nil];
    else if ([c isEqual:@"fullscreen"])
        [self fullscreen:nil];
    else if ([c isEqual:@"display"])
        [self moveDisplay:nil];
    else if ([c isEqual:@"screenshot"])
        [self screenshot:nil];
    else if ([c isEqual:@"mute"])
        [self sound:nil];
    else if ([c isEqual:@"eject-cd"] || [c isEqual:@"eject-disk"])
        [_actions ejectMedia:[c isEqual:@"eject-disk"]];
    else if ([c isEqual:@"export"])
        [_actions exportExchangeFiles];
    else if ([c isEqual:@"insert"] && paths.count == 1 && [paths[0] isKindOfClass:NSString.class])
        [_actions insertMediaImage:paths[0]];
    else if ([c isEqual:@"files"]) {
        NSMutableArray<NSURL *> *urls = [NSMutableArray array];
        for (id p in paths)
            if ([p isKindOfClass:NSString.class])
                [urls addObject:[NSURL fileURLWithPath:p]];
        if (urls.count)
            [_actions exchangeFiles:urls];
    }
}
/* In full screen: Option down lets the Mac's menu bar come at the top edge; back below the bar without Option, the
 * edge is the guest's again. Options are switched between the two full-screen pairs AppKit accepts. */
- (void)menuReveal:(NSEvent *)e {
    if (_stopped || !(self.window.styleMask & NSWindowStyleMaskFullScreen))
        return;
    const NSApplicationPresentationOptions hide = NSApplicationPresentationHideDock | NSApplicationPresentationHideMenuBar,
                                           show = NSApplicationPresentationAutoHideDock |
                                                  NSApplicationPresentationAutoHideMenuBar;
    BOOL option = (e.modifierFlags & NSEventModifierFlagOption) != 0;
    BOOL change = NO;
    if (option && !_menuReveal)
        change = _menuReveal = YES;
    else if (!option && _menuReveal && e.type == NSEventTypeMouseMoved &&
             NSEvent.mouseLocation.y < NSMaxY(self.window.screen.frame) - 40) {
        _menuReveal = NO;
        change = YES;
    }
    if (change) {
        NSApplicationPresentationOptions o = NSApp.presentationOptions & ~(hide | show);
        @try {
            NSApp.presentationOptions = o | (_menuReveal ? show : hide);
        } @catch (NSException *x) {
            _menuReveal = NO;
        }
    }
}
- (void)screenshot:(id)sender {
    (void)sender;
    [_actions takeScreenshot];
}
/* View > Sound: an item's tag is its volume, 0 is Mute (toggled); nil (the launcher's Mute or Unmute) toggles Mute. */
- (void)sound:(NSMenuItem *)sender {
    if (sender.tag > 0) {
        _volume = (int)sender.tag;
        _muted = NO;
    } else
        _muted = !_muted;
    [self showSound];
}
/* The Sound menu's checkmarks and the gain from the volume and mute. */
- (void)showSound {
    pt_audio_set_gain(_muted ? 0 : _volume / 100.0f);
    for (NSMenuItem *i in _soundMenu.itemArray)
        i.state = (i.tag ? !_muted && i.tag == _volume : _muted) && !i.isSeparatorItem ? NSControlStateValueOn
                                                                                         : NSControlStateValueOff;
}
/* Media > Recent Disk Images, made as it opens. */
- (void)menuNeedsUpdate:(NSMenu *)menu {
    if (menu != _recentMenu)
        return;
    [menu removeAllItems];
    for (NSString *p in PTRecentImages()) {
        NSMenuItem *i = [self item:p.lastPathComponent selector:@selector(recent:) menu:menu tag:0];
        i.representedObject = p;
        i.toolTip = p;
    }
    if (menu.numberOfItems) {
        [menu addItem:[NSMenuItem separatorItem]];
        [self item:PTL(@"Clear Menu") selector:@selector(clearRecent:) menu:menu tag:0];
    } else
        [menu addItemWithTitle:PTL(@"No Recent Disk Images") action:NULL keyEquivalent:@""];
}
- (void)recent:(NSMenuItem *)sender {
    if ([sender.representedObject isKindOfClass:NSString.class])
        [_actions insertMediaImage:sender.representedObject];
}
- (void)clearRecent:(id)sender {
    (void)sender;
    PTSetRecentImages(@[]);
}
/* The engine's Dock icon (PTStandActions, applicationDockMenu): the commands one most wants without the window. */
- (NSMenu *)dockMenu {
    NSMenu *m = [NSMenu new];
    [self item:_paused ? PTL(@"Resume") : PTL(@"Pause") selector:@selector(pause:) menu:m tag:0];
    [self item:PTL(@"CPU Speed…") selector:@selector(showSpeed:) menu:m tag:0];
    [self item:PTL(@"Take Screenshot") selector:@selector(screenshot:) menu:m tag:0];
    [self item:_muted ? PTL(@"Unmute Sound") : PTL(@"Mute Sound") selector:@selector(sound:) menu:m tag:0];
    [self item:PTL(@"Full Screen") selector:@selector(fullscreen:) menu:m tag:0];
    [m addItem:[NSMenuItem separatorItem]];
    [self item:PTL(@"Shut Down") selector:@selector(shutdown:) menu:m tag:0];
    return m;
}
- (BOOL)validateMenuItem:(NSMenuItem *)item {
    return item.action != @selector(moveDisplay:) || (!_stopped && NSScreen.screens.count > 1);
}
/* View > Move to Other Display (owner 6.12; two displays): the window to the other display, centred, its size kept where
 * it fits; from full screen it goes out, over and back in. The guest's mode stays as it is: the picture is fitted. */
- (void)moveDisplay:(id)sender {
    (void)sender;
    NSScreen *to = nil;
    for (NSScreen *s in NSScreen.screens)
        if (!to && s != self.window.screen)
            to = s;
    if (!to || _stopped)
        return;
    if (self.window.styleMask & NSWindowStyleMaskFullScreen) {
        _moveTo = to;
        [self.window toggleFullScreen:nil];
    } else
        [self placeOn:to];
}
/* The window centred on screen s, no larger than its visible area. */
- (void)placeOn:(NSScreen *)s {
    NSRect v = s.visibleFrame, f = self.window.frame;
    f.size = NSMakeSize(fmin(f.size.width, v.size.width), fmin(f.size.height, v.size.height));
    f.origin = NSMakePoint(round(NSMidX(v) - f.size.width / 2), round(NSMidY(v) - f.size.height / 2));
    [self.window setFrame:f display:YES];
}
/* A display connected: a hint where to move the window. */
- (void)screensChanged {
    NSUInteger n = NSScreen.screens.count;
    if (!_stopped && n > _displays)
        [self showHint:[NSString stringWithFormat:PTL(@"%@ connected · View › Move to Other Display"),
                                                  NSScreen.screens.lastObject.localizedName]];
    _displays = n;
}
/* A note over the picture for a few seconds (the way to the Mac's menu bar when full screen starts). */
- (void)showHint:(NSString *)text {
    [_hint removeFromSuperview];
    NSView *box = [NSView new];
    box.wantsLayer = YES;
    box.layer.backgroundColor = [NSColor colorWithWhite:0 alpha:0.72].CGColor;
    box.layer.cornerRadius = 10;
    box.translatesAutoresizingMaskIntoConstraints = NO;
    NSTextField *label = [NSTextField wrappingLabelWithString:text];
    label.alignment = NSTextAlignmentCenter;
    label.preferredMaxLayoutWidth = MAX(120, NSWidth(_displayView.bounds) - 80);
    label.font = [NSFont systemFontOfSize:14 weight:NSFontWeightMedium];
    label.textColor = NSColor.whiteColor;
    label.translatesAutoresizingMaskIntoConstraints = NO;
    [box addSubview:label];
    [_displayView addSubview:box];
    [NSLayoutConstraint activateConstraints:@[
        [label.leadingAnchor constraintEqualToAnchor:box.leadingAnchor constant:16],
        [label.trailingAnchor constraintEqualToAnchor:box.trailingAnchor constant:-16],
        [label.topAnchor constraintEqualToAnchor:box.topAnchor constant:8],
        [label.bottomAnchor constraintEqualToAnchor:box.bottomAnchor constant:-8],
        [box.centerXAnchor constraintEqualToAnchor:_displayView.centerXAnchor],
        [box.widthAnchor constraintLessThanOrEqualToAnchor:_displayView.widthAnchor constant:-32],
        [box.topAnchor constraintEqualToAnchor:_displayView.topAnchor constant:48]
    ]];
    _hint = box;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)6 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
        [NSAnimationContext
                runAnimationGroup:^(NSAnimationContext *ctx) {
                    ctx.duration = 0.6;
                    box.animator.alphaValue = 0;
                }
                completionHandler:^{
                    [box removeFromSuperview];
                }];
    });
}
- (void)windowDidEnterFullScreen:(NSNotification *)note {
    (void)note;
    [self showHint:PTL(@"Hold ⌥ Option at the top edge for the Mac menu bar · ⌃⌘F leaves full screen")];
    [self.window makeFirstResponder:_displayView];
    if (_displayView.viewportChanged)
        _displayView.viewportChanged(_displayView.metalLayer, _displayView.bounds.size, self.window.backingScaleFactor,
                                     YES);
}
/* Both edges belong to the guest. Ctrl+Cmd+F leaves full screen. */
- (NSApplicationPresentationOptions)window:(NSWindow *)window
        willUseFullScreenPresentationOptions:(NSApplicationPresentationOptions)proposed {
    (void)window;
    return (proposed & ~(NSApplicationPresentationAutoHideDock | NSApplicationPresentationAutoHideMenuBar)) |
           NSApplicationPresentationHideDock | NSApplicationPresentationHideMenuBar;
}
/* Right after a restart the previous process's full-screen Space is still closing and the request fails: try again. */
- (void)windowDidFailToEnterFullScreen:(NSWindow *)window {
    if (!_stopped && _fullScreenRetries++ < 6)
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC / 2), dispatch_get_main_queue(), ^{
            if (window.isVisible)
                [window toggleFullScreen:nil];
        });
}
- (void)windowWillExitFullScreen:(NSNotification *)note {
    (void)note;
    _menuReveal = NO;
    if (_displayView.inputPolicyEnabled)
        [_displayView setRelativeCapture:NO];
}
- (void)windowDidExitFullScreen:(NSNotification *)note {
    (void)note;
    [self.window makeFirstResponder:_displayView];
    if (_displayView.viewportChanged)
        _displayView.viewportChanged(_displayView.metalLayer, _displayView.bounds.size, self.window.backingScaleFactor,
                                     NO);
    if (_moveTo && !_stopped) { /* Move to Other Display from full screen: over, then full screen there (retries below) */
        [self placeOn:_moveTo];
        dispatch_async(dispatch_get_main_queue(), ^{
            [self.window toggleFullScreen:nil];
        });
    }
    _moveTo = nil;
}
- (void)updateCaptureSuggestion {
    _captureButton.hidden = !pt_env_flag("PT_R1_UX") || _stopped || !_displayView.captureSuggested;
}
- (void)guestStopped {
    _stopped = YES;
    [_speedPanel close];
    _speedPanel = nil;
    if (_commandObserver)
        [[NSDistributedNotificationCenter defaultCenter] removeObserver:_commandObserver];
    if (_revealMonitor)
        [NSEvent removeMonitor:_revealMonitor];
    if (_screenObserver)
        [[NSNotificationCenter defaultCenter] removeObserver:_screenObserver];
    _commandObserver = _revealMonitor = _screenObserver = nil;
    for (NSTrackingArea *t in _displayView.trackingAreas.copy)
        if (t.owner == self)
            [_displayView removeTrackingArea:t]; /* owner is not retained */
    [_displayView detach];
    _displayView.viewportChanged = nil;
    _displayView.filesDropped = nil;
    _actions = nil;
    for (NSMenu *menu in @[ _machineMenu, _mediaMenu, _viewMenu ])
        for (NSMenuItem *item in menu.itemArray) {
            item.enabled = NO;
            item.target = nil;
            item.action = NULL;
        }
    [self close];
}
@end
