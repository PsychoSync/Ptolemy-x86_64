/* SPDX-License-Identifier: GPL-2.0-or-later
 * The About window: of Ptolemy (the launcher and the machine's window) and of Ptolemy Tools in Mac OS X 10.2-10.5. The
 * icon, the name, a few lines; a click on the icon turns the window into a fifteen puzzle, a click beside the board
 * turns it back. The picture of the puzzle is a plate of one bit a pixel that moves while it is being put together:
 * Mars as the Almagest has it, from today on. One source for three builds - the launcher and the engine (ARC, macOS 15
 * and later) and Ptolemy Tools (GCC 4.0, manual retain/release, 10.2 and later) - so: only API that all of them have,
 * no retain or release (the one window lives as long as the application), ASCII string literals, and numbers where the
 * constants were renamed (window style 1 | 2 = titled | closable, compositing 2 = source over, 1 << 19 = the Option
 * key). Included by one file of each program; what is above __OBJC__ is plain C (tests/about-plate.c). */
#ifndef PT_ABOUT_H
#define PT_ABOUT_H
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* Mars by the Almagest. The Earth is at 0, 0 and longitude 0 (Aries 0) is along x. The deferent has radius 60; its
 * centre is 6 from the Earth towards the apogee, the equant 12. Seen from the equant the centre of the epicycle goes
 * round evenly (the mean longitude); the planet is 39;30 from that centre, in the direction from the Earth to the mean
 * Sun. The numbers: X 7-9 (the circles, the apogee, the position at the epoch), IX 3-4 (the motions a day, written here
 * in sixtieths as the book has them), the apogee moves a degree in a hundred Egyptian years (36500 days). `days` are
 * counted from the epoch: noon at Alexandria, 1 Thoth of Nabonassar's year 1 (26 February 747 BC). */
#define PT_ABOUT_EPOCH 1448637.917 /* that noon as a Julian day at Greenwich */
typedef struct {
    double cx, cy, qx, qy; /* the centre of the deferent, the equant */
    double gx, gy, px, py; /* the centre of the epicycle, the planet */
    double sun;            /* the longitude of the mean Sun, radians */
    double longitude;      /* of the planet as the Earth sees it, degrees from 0 to 360 */
} PtAboutMars;
static double pt_about_sixtieths(int a, int b, int c, int d, int e, int f) {
    return (a + (b + (c + (d + (e + f / 60.0) / 60) / 60) / 60) / 60) / 60;
}
/* Mars by Ptolemy's own model, `days` after its epoch: the mean motions, the equant, the deferent and the epicycle, and
 * the longitude the Earth sees. */
static PtAboutMars pt_about_mars(double days) {
    const double degree = 3.14159265358979323846 / 180;
    double mean = (3 + 32 / 60.0 + days * pt_about_sixtieths(31, 26, 36, 53, 51, 33)) * degree;
    double anomaly = (327 + 13 / 60.0 + days * pt_about_sixtieths(27, 41, 40, 19, 20, 58)) * degree;
    double apogee = (106 + 40 / 60.0 + days / 36500) * degree;
    double ux = cos(mean), uy = sin(mean), ax = cos(apogee), ay = sin(apogee);
    /* From the equant along u to the deferent: |6 a + t u| = 60. */
    double along = 6 * (ax * ux + ay * uy), t = sqrt(along * along - 36 + 3600) - along;
    PtAboutMars m;
    m.cx = 6 * ax;
    m.cy = 6 * ay;
    m.qx = 12 * ax;
    m.qy = 12 * ay;
    m.gx = m.qx + t * ux;
    m.gy = m.qy + t * uy;
    m.sun = mean + anomaly;
    m.px = m.gx + 39.5 * cos(m.sun);
    m.py = m.gy + 39.5 * sin(m.sun);
    m.longitude = atan2(m.py, m.px) / degree;
    if (m.longitude < 0)
        m.longitude += 360;
    return m;
}
/* "February 2027: Mars in Leo 25;08, retrograde" - the month of the Gregorian calendar, the sign, degrees;minutes. */
typedef struct { long year; int month, sign, degree, minute, retrograde; } PtAboutDate;
static PtAboutDate pt_about_date(double days) {
    long l = (long)floor(days + PT_ABOUT_EPOCH + 0.5) + 68569, n = 4 * l / 146097, i, j;
    double now = pt_about_mars(days).longitude, back = now - pt_about_mars(days - 1).longitude;
    int minutes = (int)floor(now * 60);
    l -= (146097 * n + 3) / 4;
    i = 4000 * (l + 1) / 1461001;
    l -= 1461 * i / 4 - 31;
    j = 80 * l / 2447;
    back -= 360 * floor(back / 360 + 0.5);
    PtAboutDate date = {100 * (n - 49) + i + j / 11, (int)((j + 1 - 12 * (j / 11)) % 12),
                        minutes / 1800 % 12, minutes / 60 % 30, minutes % 60, back < 0};
    return date;
}
#if !defined(__OBJC__) || (!defined(__arm64__) && !defined(__x86_64__))
static void pt_about_caption(char *out, size_t size, double days) {
    static const char *const month[12] = {"January", "February", "March",     "April",   "May",      "June",
                                          "July",    "August",   "September", "October", "November", "December"};
    static const char *const sign[12] = {"Aries", "Taurus",  "Gemini",      "Cancer",    "Leo",      "Virgo",
                                         "Libra", "Scorpio", "Sagittarius", "Capricorn", "Aquarius", "Pisces"};
    PtAboutDate d = pt_about_date(days);
    snprintf(out, size, "%s %ld: Mars in %s %d;%02d%s", month[d.month], d.year, sign[d.sign], d.degree, d.minute,
             d.retrograde ? ", retrograde" : "");
}
#endif

/* The plate: 112 x 112 pixels of one bit, row 0 at the top, a byte a pixel (1 is ink); a piece is 28 pixels wide. The
 * Earth is in the middle, 0.47 pixels to a part of the model. */
enum { PT_ABOUT_SIDE = 112, PT_ABOUT_PIECE = 28 };
static double pt_about_x(double x) { return 56 + 0.47 * x; }
static double pt_about_y(double y) { return 56 - 0.47 * y; }
static void pt_about_dot(unsigned char *p, int x, int y, int ink) {
    if (x >= 0 && x < PT_ABOUT_SIDE && y >= 0 && y < PT_ABOUT_SIDE)
        p[y * PT_ABOUT_SIDE + x] = (unsigned char)(ink == 2 ? (x + y) & 1 : ink);
}
/* A circle a pixel thick; `dash` > 0 leaves every other stretch of that many pixels out. */
static void pt_about_ring(unsigned char *p, double cx, double cy, double r, int dash) {
    int x, y;
    for (y = (int)floor(cy - r - 1); y <= cy + r + 1; y++)
        for (x = (int)floor(cx - r - 1); x <= cx + r + 1; x++) {
            double d = (x - cx) * (x - cx) + (y - cy) * (y - cy);
            if (d > (r - 0.5) * (r - 0.5) && d < (r + 0.5) * (r + 0.5) &&
                !(dash && ((int)floor((atan2(y - cy, x - cx) + 4) * r / dash) & 1)))
                pt_about_dot(p, x, y, 1);
        }
}
/* A disc: 0 of paper, 1 of ink, 2 of grey (every other pixel). */
static void pt_about_disc(unsigned char *p, double cx, double cy, double r, int ink) {
    int x, y;
    for (y = (int)floor(cy - r); y <= cy + r; y++)
        for (x = (int)floor(cx - r); x <= cx + r; x++)
            if ((x - cx) * (x - cx) + (y - cy) * (y - cy) <= r * r)
                pt_about_dot(p, x, y, ink);
}
/* A line; `dash` > 1 inks one pixel in that many. */
static void pt_about_stroke(unsigned char *p, double x0, double y0, double x1, double y1, int dash) {
    int i, n = (int)ceil(fabs(x1 - x0) > fabs(y1 - y0) ? fabs(x1 - x0) : fabs(y1 - y0));
    for (i = 0; i <= n; i += dash > 1 ? dash : 1)
        pt_about_dot(p, (int)floor(x0 + (x1 - x0) * i / (n ? n : 1) + 0.5),
                     (int)floor(y0 + (y1 - y0) * i / (n ? n : 1) + 0.5), 1);
}
/* The plate on a day. Fixed: the circle of the zodiac with a mark every ten degrees and a longer one at every sign
 * (the longest at Aries 0), a crescent and stars in the corners - they tell the outer pieces apart. Moving: the
 * deferent (dashed; it turns with the apogee), the Earth, the centre and the equant in a row, the Sun on its way round
 * the Earth, the epicycle with its radius, which keeps parallel to the line from the Earth to the Sun, the planet, the
 * line of sight from the Earth through it to the zodiac, and the planet's way over the last 800 days. */
static void pt_about_scene(unsigned char *p, double days) {
    static const signed char star[][3] = {{22, 3, 0},   {4, 19, 0},    {15, 12, 0},   {94, 3, 0},
                                          {103, 12, 1}, {108, 21, 0},  {99, 7, 0},    {3, 90, 0},
                                          {11, 99, 1},  {20, 108, 0},  {6, 107, 0},   {108, 93, 0},
                                          {97, 108, 0}, {104, 103, 1}, {107, 108, 0}, {101, 97, 0}};
    PtAboutMars m = pt_about_mars(days);
    double ex = pt_about_x(0), ey = pt_about_y(0), px = pt_about_x(m.px), py = pt_about_y(m.py), far;
    int i;
    memset(p, 0, PT_ABOUT_SIDE * PT_ABOUT_SIDE);
    for (i = 0; i < (int)(sizeof star / sizeof star[0]); i++) {
        pt_about_dot(p, star[i][0], star[i][1], 1);
        if (star[i][2]) {
            pt_about_dot(p, star[i][0] - 1, star[i][1], 1);
            pt_about_dot(p, star[i][0] + 1, star[i][1], 1);
            pt_about_dot(p, star[i][0], star[i][1] - 1, 1);
            pt_about_dot(p, star[i][0], star[i][1] + 1, 1);
        }
    }
    pt_about_disc(p, 9, 9, 5, 1);
    pt_about_disc(p, 11.5, 7.5, 4.6, 0);
    pt_about_ring(p, ex, ey, 55, 0);
    for (i = 0; i < 36; i++) {
        double c = cos(i * 3.14159265358979323846 / 18), s = sin(i * 3.14159265358979323846 / 18);
        double from = !i ? 47.5 : i % 3 ? 53 : 50.5;
        pt_about_stroke(p, ex + from * c, ey - from * s, ex + 55 * c, ey - 55 * s, 0);
    }
    pt_about_ring(p, pt_about_x(m.cx), pt_about_y(m.cy), 0.47 * 60, 3);
    for (i = 1; i <= 200; i++) {
        PtAboutMars was = pt_about_mars(days - 4 * i);
        pt_about_dot(p, (int)floor(pt_about_x(was.px) + 0.5), (int)floor(pt_about_y(was.py) + 0.5), 1);
    }
    far = 47 / sqrt((px - ex) * (px - ex) + (py - ey) * (py - ey));
    pt_about_stroke(p, ex, ey, ex + (px - ex) * far, ey + (py - ey) * far, 3);
    pt_about_ring(p, pt_about_x(m.gx), pt_about_y(m.gy), 0.47 * 39.5, 0);
    pt_about_stroke(p, pt_about_x(m.gx), pt_about_y(m.gy), px, py, 0);
    pt_about_disc(p, ex + 13 * cos(m.sun), ey - 13 * sin(m.sun), 5, 0);
    pt_about_ring(p, ex + 13 * cos(m.sun), ey - 13 * sin(m.sun), 2.4, 0);
    for (i = 0; i < 4; i++)
        pt_about_dot(p, (int)floor(ex + 13 * cos(m.sun) + 0.5) + (i < 2 ? 2 * i * 5 - 5 : 0),
                     (int)floor(ey - 13 * sin(m.sun) + 0.5) + (i < 2 ? 0 : 2 * (i - 2) * 5 - 5), 1);
    pt_about_disc(p, ex, ey, 1.5, 1);
    pt_about_dot(p, (int)floor(pt_about_x(m.cx) + 0.5), (int)floor(pt_about_y(m.cy) + 0.5), 1);
    pt_about_ring(p, floor(pt_about_x(m.qx) + 0.5), floor(pt_about_y(m.qy) + 0.5), 1, 0);
    pt_about_disc(p, px, py, 3.4, 0);
    pt_about_disc(p, px, py, 2.3, 1);
}
/* Whether the fifteen puzzle is solved: tiles 1-15 in order. */
static int pt_about_solved(const int *board) {
    int i;
    for (i = 0; i < 15; i++)
        if (board[i] != i + 1)
            return 0;
    return 1;
}
/* The board: every piece shows its own part of the plate wherever it lies, inside a frame of ink; the gap is grey.
 * `numbers` writes each piece's number into its corner. Put together, the board is the plate, whole and unframed. */
static void pt_about_board(unsigned char *out, const unsigned char *plate, const int *board, int numbers) {
    /* Digits of 3 x 5 pixels: an octal figure a row, from the top. */
    static const unsigned short digit[10] = {075557, 026227, 071747, 071717, 055711,
                                             074717, 074757, 071111, 075757, 075717};
    int solved = pt_about_solved(board), i, x, y;
    for (i = 0; i < 16; i++) {
        int home = board[i] ? board[i] - 1 : solved ? 15 : -1;
        unsigned char *to = out + (i / 4 * PT_ABOUT_SIDE + i % 4) * PT_ABOUT_PIECE;
        const unsigned char *from = plate + (home < 0 ? 0 : (home / 4 * PT_ABOUT_SIDE + home % 4) * PT_ABOUT_PIECE);
        for (y = 0; y < PT_ABOUT_PIECE; y++)
            for (x = 0; x < PT_ABOUT_PIECE; x++) {
                int frame = !solved && (!x || !y || x == PT_ABOUT_PIECE - 1 || y == PT_ABOUT_PIECE - 1);
                to[y * PT_ABOUT_SIDE + x] =
                    (unsigned char)(home < 0 ? (x + y) & 1 : frame || from[y * PT_ABOUT_SIDE + x]);
            }
        /* A box of ink, 7 pixels high, with the number left as paper: one digit, or two with a column between. */
        if (numbers && home >= 0 && !solved)
            for (y = 0; y < 7; y++)
                for (x = 0; x < (home < 9 ? 5 : 9); x++) {
                    int n = home + 1, second = home >= 9 && x >= 4, dx = second ? x - 5 : x - 1;
                    int d = home < 9 ? n : second ? n % 10 : n / 10;
                    to[(y + 1) * PT_ABOUT_SIDE + x + 1] =
                        !(y >= 1 && y <= 5 && dx >= 0 && dx <= 2 && (digit[d] >> (14 - (y - 1) * 3 - dx) & 1));
                }
    }
}

#ifdef __OBJC__
#import <Cocoa/Cocoa.h>

#if defined(__arm64__) || defined(__x86_64__)
#import "../../include/pt_localization.h"
#else
#define PTL(key) (key)
#endif
@interface PTAboutView : NSView {
    NSString *aboutText; /* the name, then the lines, separated by newlines */
    int board[16];       /* the tile at row i / 4, column i % 4; 0 is the gap */
    int moves;
    BOOL puzzle, numbers;
    double days;    /* the day the plate shows, counted as pt_about_mars counts */
    NSTimer *timer; /* moves the plate on while the puzzle is on screen */
}
+ (void)showTitle:(NSString *)title text:(NSString *)text;
+ (void)showPtolemy:(NSString *)version;
@end

static NSRect pt_about_icon(NSRect b) { return NSMakeRect(NSMidX(b) - 32, NSMaxY(b) - 88, 64, 64); }
/* The board: 224 points, two to a pixel of the plate. */
static NSRect pt_about_tile(NSRect b, int i) { return NSMakeRect(NSMidX(b) - 112 + i % 4 * 56, NSMaxY(b) - 66 - i / 4 * 56, 56, 56); }
static void pt_about_line(NSString *s, NSFont *f, NSColor *c, NSRect b, double y) {
    NSDictionary *a = [NSDictionary dictionaryWithObjectsAndKeys:f, NSFontAttributeName, c, NSForegroundColorAttributeName, nil];
    [s drawAtPoint:NSMakePoint(NSMidX(b) - [s sizeWithAttributes:a].width / 2, y) withAttributes:a];
}

@implementation PTAboutView
+ (void)showTitle:(NSString *)title text:(NSString *)text {
    static NSWindow *window;
    static PTAboutView *view;
    if (!window) {
        window = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 360, 280) styleMask:1 | 2
                                               backing:NSBackingStoreBuffered defer:YES];
        [window setReleasedWhenClosed:NO];
        view = [[PTAboutView alloc] initWithFrame:NSMakeRect(0, 0, 360, 280)];
        [window setContentView:view];
        [window center];
    }
    [window setTitle:title];
    view->aboutText = [text copy];
    view->puzzle = NO; /* the timer, if there is one, sees it and stops */
    [view setNeedsDisplay:YES];
    [NSApp activateIgnoringOtherApps:YES];
    [window makeKeyAndOrderFront:nil];
}
+ (void)showPtolemy:(NSString *)version {
    [self showTitle:PTL(@"About Ptolemy")
               text:[NSString stringWithFormat:PTL(@"Ptolemy\nVersion %@\nMac OS for PowerPC on Apple silicon\n"
                                                "Firmware: OpenBIOS, Ptolemy's fork (GPL-2.0)\n"
                                                "Ptolemy is free software (GPL-2.0-or-later)"),
                                               version]];
}
/* Random slides from the solved board: every board reached this way can be solved. */
- (void)shuffle {
    static const int step[4] = {-4, 4, -1, 1};
    int i, gap = 15;
    for (i = 0; i < 15; i++)
        board[i] = i + 1;
    board[15] = 0;
    srandom((unsigned)time(NULL));
    for (i = 0; i < 500; i++) {
        int d = step[random() % 4], to = gap + d;
        if (to < 0 || to > 15 || ((d == 1 || d == -1) && to / 4 != gap / 4))
            continue;
        board[gap] = board[to];
        board[to] = 0;
        gap = to;
    }
    moves = 0;
}
- (void)drawRect:(NSRect)dirty {
    NSRect b = [self bounds];
    NSColor *ink = [NSColor controlTextColor];
    int i;
    (void)dirty;
    if (!puzzle) {
        NSArray *lines = [aboutText componentsSeparatedByString:@"\n"];
        [[NSApp applicationIconImage] drawInRect:pt_about_icon(b) fromRect:NSZeroRect operation:2 fraction:1];
        pt_about_line([lines objectAtIndex:0], [NSFont boldSystemFontOfSize:14], ink, b, NSMaxY(b) - 118);
        for (i = 1; i < (int)[lines count]; i++)
            pt_about_line([lines objectAtIndex:i], [NSFont systemFontOfSize:11], ink, b, NSMaxY(b) - 128 - 17 * i);
        return;
    }
    /* The board in the manner of the first Macintosh: ink on paper, a pixel of two points, grey made of every other
     * pixel; a black frame and its shadow. Each row of the board goes to the screen as its runs of ink. */
    unsigned char plate[PT_ABOUT_SIDE * PT_ABOUT_SIDE], pixels[PT_ABOUT_SIDE * PT_ABOUT_SIDE];
    NSRect all = NSMakeRect(NSMidX(b) - 112, NSMaxY(b) - 234, 224, 224), runs[PT_ABOUT_SIDE / 2];
    NSFont *font = [NSFont fontWithName:@"Geneva" size:9];
    int x, y;
    if (!font)
        font = [NSFont systemFontOfSize:9];
    pt_about_scene(plate, days);
    pt_about_board(pixels, plate, board, numbers);
    [[NSColor blackColor] set];
    NSRectFill(NSOffsetRect(NSInsetRect(all, -2, -2), 3, -3));
    NSRectFill(NSInsetRect(all, -2, -2));
    [[NSColor whiteColor] set];
    NSRectFill(all);
    [[NSColor blackColor] set];
    for (y = 0; y < PT_ABOUT_SIDE; y++) {
        const unsigned char *row = pixels + y * PT_ABOUT_SIDE;
        int n = 0;
        for (x = 0; x < PT_ABOUT_SIDE; x++)
            if (row[x] && (!x || !row[x - 1])) {
                for (i = x; i < PT_ABOUT_SIDE && row[i]; i++) {
                }
                runs[n++] = NSMakeRect(NSMinX(all) + 2 * x, NSMaxY(all) - 2 * (y + 1), 2 * (i - x), 2);
            }
        NSRectFillList(runs, n);
    }
#if defined(__arm64__) || defined(__x86_64__)
    PtAboutDate d = pt_about_date(days);
    NSArray *signs = @[PTL(@"Aries"), PTL(@"Taurus"), PTL(@"Gemini"), PTL(@"Cancer"), PTL(@"Leo"), PTL(@"Virgo"),
                       PTL(@"Libra"), PTL(@"Scorpio"), PTL(@"Sagittarius"), PTL(@"Capricorn"), PTL(@"Aquarius"), PTL(@"Pisces")];
    NSString *caption = [NSString stringWithFormat:PTL(@"Almagest · %ld-%02d · Mars · %@ %d°%02d′%@"),
                         d.year, d.month + 1, signs[d.sign], d.degree, d.minute, d.retrograde ? PTL(@" (retrograde)") : @""];
    pt_about_line(caption, font, ink, b, NSMaxY(b) - 256);
#else
    char caption[80];
    pt_about_caption(caption, sizeof caption, days);
    pt_about_line([NSString stringWithFormat:@"Almagest, %s", caption], font, ink, b, NSMaxY(b) - 256);
#endif
    pt_about_line(pt_about_solved(board) && moves
                      ? [NSString stringWithFormat:PTL(@"Put together in %d moves. Click outside to go back."), moves]
                      : PTL(@"Click a piece by the gap. Option: numbers. Outside: back."),
                  font, ink, b, NSMaxY(b) - 271);
}
/* Four days a tick, fifteen ticks a second: Mars goes round in eleven seconds. Stops once the puzzle is gone. */
- (void)tick:(NSTimer *)sender {
    (void)sender;
    if (!puzzle || ![[self window] isVisible]) {
        [timer invalidate];
        timer = nil;
        puzzle = NO;
    } else
        days += 4;
    [self setNeedsDisplay:YES];
}
- (void)mouseDown:(NSEvent *)event {
    NSPoint p = [self convertPoint:[event locationInWindow] fromView:nil];
    NSRect b = [self bounds];
    int i, gap = 0;
    if (!puzzle) {
        if (NSPointInRect(p, pt_about_icon(b))) {
            [self shuffle];
            puzzle = YES;
            days = (double)time(NULL) / 86400 + 2440587.5 - PT_ABOUT_EPOCH;
            if (!timer)
                timer = [NSTimer scheduledTimerWithTimeInterval:1 / 15.0 target:self selector:@selector(tick:)
                                                       userInfo:nil repeats:YES];
            [self setNeedsDisplay:YES];
        }
        return;
    }
    if ([event modifierFlags] & (1 << 19)) {
        numbers = !numbers;
        [self setNeedsDisplay:YES];
        return;
    }
    for (i = 0; i < 16; i++)
        if (!board[i])
            gap = i;
    for (i = 0; i < 16; i++)
        if (NSPointInRect(p, pt_about_tile(b, i))) {
            int d = i > gap ? i - gap : gap - i;
            if (d == 4 || (d == 1 && i / 4 == gap / 4)) {
                board[gap] = board[i];
                board[i] = 0;
                moves++;
                [self setNeedsDisplay:YES];
            }
            return;
        }
    puzzle = NO;
    [self setNeedsDisplay:YES];
}
@end
#endif /* __OBJC__ */
#endif
