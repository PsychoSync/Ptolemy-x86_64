/* SPDX-License-Identifier: GPL-2.0-or-later */
#import "display_macos.h"
/* The guest system's name for menus and messages: the launcher passes PT_GUEST_SYSTEM (Tiger, Panther, Mac OS 9...). */
static inline NSString *PTGuestName(void) {
    const char *s = getenv("PT_GUEST_SYSTEM");
    return s && *s && strlen(s) < 32 ? @(s) : @"Mac OS X";
}
/* Disk images given to a machine lately, newest first (Media > Recent Disk Images, Ptolemy's Machine menu): in
 * Ptolemy's own defaults, so the launcher and every machine share them; only images still there. */
static inline NSArray<NSString *> *PTRecentImages(void) {
    NSArray *all = [[[NSUserDefaults alloc] initWithSuiteName:@"org.ptolemy.experimental"] stringArrayForKey:@"RecentDiskImages"];
    return [(all ?: @[]) filteredArrayUsingPredicate:[NSPredicate predicateWithBlock:^BOOL(NSString *p, NSDictionary *b) {
                    (void)b;
                    return [NSFileManager.defaultManager fileExistsAtPath:p];
                }]];
}
static inline void PTSetRecentImages(NSArray<NSString *> *paths) {
    [[[NSUserDefaults alloc] initWithSuiteName:@"org.ptolemy.experimental"] setObject:paths forKey:@"RecentDiskImages"];
}
@protocol PTGuestWindowActions <NSObject>
/* Main thread -> the machine adapter's queue; never call devices here. */
- (void)pauseGuest:(BOOL)pause;
- (unsigned)guestCPUSpeed:(unsigned)percent;
- (void)resetGuest; /* ask Tiger to restart / shut down (Ptolemy Tools), as its Apple menu does */
- (void)shutdownGuest;
- (void)forceStopGuest:(BOOL)restart; /* stop at once, as a power switch; Tiger's unsaved writes are lost */
- (void)chooseMediaImage;
- (void)insertMediaImage:(NSString *)path; /* the launcher's Insert Disk Image (its own panel) */
- (void)chooseExternalDisk; /* experimental: a whole external disk of the Mac, read-only */
- (void)ejectMedia:(NSInteger)slot; /* 0 CD/DVD, 1 USB disk */
- (void)exchangeFiles:(NSArray<NSURL *> *)files;
- (void)dropFiles:(NSArray<NSURL *> *)files; /* on the window: a lone disk image may be inserted instead */
- (void)exportExchangeFiles;
- (void)setGuestScaling:(NSInteger)mode; /* 0 fit, 1 integer, 2 stretch */
- (BOOL)guestUpscale:(BOOL)toggle; /* MetalFX upscaling of the frame: its state, changed first if toggle */
- (NSInteger)guestVoodoo5Screen:(BOOL)toggle; /* View > Voodoo5 Screen as guestUpscale; -1: no such screen */
- (void)resizeGuestLayer:(CAMetalLayer *)layer points:(CGSize)points scale:(CGFloat)scale fullscreen:(BOOL)fullscreen;
- (void)guestWindowFocused:(BOOL)focused; /* YES = key with the pointer over it, NO = key lost (clipboard sync) */
- (void)takeScreenshot; /* View > Take Screenshot: a PNG of the frame on the Desktop */
@end
@interface PTGuestWindow : NSWindowController <NSWindowDelegate>
@property(nonatomic, readonly) PTDisplayView *displayView;
@property(nonatomic, readonly) NSMenu *machineMenu, *mediaMenu, *viewMenu;
/* Actions must outlive the window; invalidate on the AppKit thread before
 * destroying machine storage, after the core/GPU report fully stopped. */
- (instancetype)initWithTitle:(NSString *)title input:(PtInputSink)sink actions:(id<PTGuestWindowActions>)actions;
- (void)setGuestPaused:(BOOL)paused;
- (void)setGuestActivity:(NSString *)activity; /* shown after the title, nil clears it */
- (void)guestStopped;
- (void)updateCaptureSuggestion;
- (void)showHint:(NSString *)text; /* a note over the picture for a few seconds */
- (NSMenu *)dockMenu;              /* the engine's Dock icon: this machine's commands */
@end
