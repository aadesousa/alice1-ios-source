// The iPhone/iPad app around the game: window, OpenGL ES drawable, start screen, controllers, sound output and the
// check for the game's files. Implements host.h. The shell is our Hotline Miami 2 port's, without vibration: this
// game has none (its only controller call is XInputGetState).
//
// UIKit owns the main thread. The game has threads of its own; one of them at a time uses OpenGL.
#import <AVFAudio/AVFAudio.h>
#import <AudioToolbox/AudioToolbox.h>
#import <CommonCrypto/CommonDigest.h>
#import <GameController/GameController.h>
#import <OpenGLES/EAGL.h>
#import <OpenGLES/ES3/gl.h>
#import <OpenGLES/ES3/glext.h>
#import <QuartzCore/QuartzCore.h>
#import <UIKit/UIKit.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <thread>
#include <pthread.h>
#include <string>
#include <unistd.h>

#include "host.h"
#include "start_menu.h"

// host::Pad's buttons, in SDL_GameControllerButton's order.
enum : uint32_t {
    kA = 1 << 0, kB = 1 << 1, kX = 1 << 2, kY = 1 << 3, kBack = 1 << 4, kStart = 1 << 6, kLeftStick = 1 << 7,
    kRightStick = 1 << 8, kLB = 1 << 9, kRB = 1 << 10, kUp = 1 << 11, kDown = 1 << 12, kLeft = 1 << 13, kRight = 1 << 14,
};

// The programs the translated code was made from: only the game's data goes with them, but the game reads these
// files too, and another release would not fit.
static NSString* const kExeName = @"alice.exe";
static NSDictionary<NSString*, NSString*>* Programs() {
    return @{
        @"alice.exe" : @"08bcbe4b549633b24c90a1ab36bf516bd8873432c68b37248c98ee4225506e50",
        @"fgamex86.dll" : @"2ead219ac0ff3afcbda8b68d0b8fc917bfd90468072a97f6fbc6581c8f60b5b5",
        @"cgamex86.dll" : @"61c20f6ac3b0e555f6ce369bd6724e1e561ad7de7d7c38632e23b02a4977743b",
    };
}

static NSString* const kSkipIntroKey = @"skipIntro";     // the legal notice before the menu

static NSString* Documents() {
    return NSSearchPathForDirectoriesInDomains(NSDocumentDirectory, NSUserDomainMask, YES).firstObject;
}

static NSString* LogPath() {
    return [Documents() stringByAppendingPathComponent:@"alice.log"];
}

#pragma mark - Pausing

// While paused the game stands still at its next frame, with the GPU idle: iOS ends an app that draws in the background.
static std::mutex g_pause_lock;
static std::condition_variable g_pause_cv;
static bool g_paused = true, g_parked = false;

static void WaitWhilePaused() {
    std::unique_lock<std::mutex> l(g_pause_lock);
    if (!g_paused) return;
    glFinish();
    g_parked = true;
    g_pause_cv.notify_all();
    g_pause_cv.wait(l, [] { return !g_paused; });
    g_parked = false;
}

static bool g_started = false;             // main thread only

static void SetPaused(bool paused) {
    std::unique_lock<std::mutex> l(g_pause_lock);
    g_paused = paused;
    g_pause_cv.notify_all();
    if (paused && g_started) g_pause_cv.wait_for(l, std::chrono::milliseconds(700), [] { return g_parked; });
}

#pragma mark - OpenGL ES, on the game's threads

static CAEAGLLayer* g_layer;               // set on the main thread before the game starts
static EAGLContext* g_context;
static GLuint g_framebuffer, g_renderbuffer;
static std::atomic<int> g_width{0}, g_height{0};   // the drawable, fixed when the game starts

void host::size(int* w, int* h) { *w = g_width, *h = g_height; }

bool host::gl_create() {
    @autoreleasepool {
        if (g_context) return true;
        g_context = [[EAGLContext alloc] initWithAPI:kEAGLRenderingAPIOpenGLES3];
        if (!g_context || ![EAGLContext setCurrentContext:g_context]) return false;
        glGenFramebuffers(1, &g_framebuffer);
        glGenRenderbuffers(1, &g_renderbuffer);
        glBindFramebuffer(GL_FRAMEBUFFER, g_framebuffer);
        glBindRenderbuffer(GL_RENDERBUFFER, g_renderbuffer);
        const BOOL stored = [g_context renderbufferStorage:GL_RENDERBUFFER fromDrawable:g_layer];
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, g_renderbuffer);
        GLint w = 0, h = 0;
        glGetRenderbufferParameteriv(GL_RENDERBUFFER, GL_RENDERBUFFER_WIDTH, &w);
        glGetRenderbufferParameteriv(GL_RENDERBUFFER, GL_RENDERBUFFER_HEIGHT, &h);
        // As a desktop's back buffer: depth and stencil too.
        GLuint depth = 0;
        glGenRenderbuffers(1, &depth);
        glBindRenderbuffer(GL_RENDERBUFFER, depth);
        glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, w, h);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, depth);
        const GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
        fprintf(stderr, "[gl] %s, drawable %dx%d, status 0x%04X\n", glGetString(GL_RENDERER), w, h, status);
        return stored && status == GL_FRAMEBUFFER_COMPLETE;
    }
}

bool host::gl_make_current(bool on) {
    @autoreleasepool {
        if (!on) glFlush();                // what this thread made must reach the next one
        return [EAGLContext setCurrentContext:on ? g_context : nil];
    }
}

uint32_t host::gl_default_framebuffer() { return g_framebuffer; }

void host::gl_swap() {
    @autoreleasepool {
        if (const GLenum e = glGetError()) {
            static int told = 0;
            if (told++ < 10) fprintf(stderr, "[gl] error 0x%04X\n", e);
        }
        GLint bound = 0;
        glGetIntegerv(GL_RENDERBUFFER_BINDING, &bound);
        glBindRenderbuffer(GL_RENDERBUFFER, g_renderbuffer);
        [g_context presentRenderbuffer:GL_RENDERBUFFER];
        glBindRenderbuffer(GL_RENDERBUFFER, (GLuint)bound);
        WaitWhilePaused();
        // 60 frames a second also on a 120 Hz display.
        using Clock = std::chrono::steady_clock;
        static Clock::time_point next = Clock::now(), report = next;
        static int frames = 0;
        const auto period = std::chrono::nanoseconds(16666667);
        next = std::max(next + period, Clock::now() - period);
        std::this_thread::sleep_until(next);
        frames++;
        const double seconds = std::chrono::duration<double>(Clock::now() - report).count();
        if (seconds > 30) {
            fprintf(stderr, "[gl] %.1f frames a second\n", frames / seconds);
            report = Clock::now(), frames = 0;
        }
    }
}

#pragma mark - Sound

static AudioComponentInstance g_audio;

static OSStatus RenderSound(void*, AudioUnitRenderActionFlags*, const AudioTimeStamp*, UInt32, UInt32 frames, AudioBufferList* out) {
    host::mix((int16_t*)out->mBuffers[0].mData, (int)frames);
    return noErr;
}

static void RunSound(bool run) {
    if (!g_audio) return;
    const OSStatus e = run ? AudioOutputUnitStart(g_audio) : AudioOutputUnitStop(g_audio);
    if (e) fprintf(stderr, "[audio] %s: %d\n", run ? "start" : "stop", (int)e);
}

void host::audio_start(int rate) {
    dispatch_async(dispatch_get_main_queue(), ^{
        AudioComponentDescription d = {kAudioUnitType_Output, kAudioUnitSubType_RemoteIO, kAudioUnitManufacturer_Apple, 0, 0};
        AudioStreamBasicDescription f = {(double)rate, kAudioFormatLinearPCM,
                                         kAudioFormatFlagIsSignedInteger | kAudioFormatFlagIsPacked, 4, 1, 4, 2, 16, 0};
        AURenderCallbackStruct cb = {RenderSound, nullptr};
        OSStatus e = AudioComponentInstanceNew(AudioComponentFindNext(nullptr, &d), &g_audio);
        if (!e) e = AudioUnitSetProperty(g_audio, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Input, 0, &f, sizeof f);
        if (!e) e = AudioUnitSetProperty(g_audio, kAudioUnitProperty_SetRenderCallback, kAudioUnitScope_Input, 0, &cb, sizeof cb);
        if (!e) e = AudioUnitInitialize(g_audio);
        fprintf(stderr, "[audio] output at %d Hz: %d\n", rate, (int)e);
        bool paused;
        {
            std::lock_guard<std::mutex> l(g_pause_lock);
            paused = g_paused;
        }
        if (!e && !paused) RunSound(true);
    });
}

void host::rumble(float, uint32_t) {}     // the game has no vibration

@interface GameView : UIView
@end
@implementation GameView
+ (Class)layerClass { return CAEAGLLayer.class; }
@end

#pragma mark - Input

static int16_t Axis(double v) { return (int16_t)std::lround(std::clamp(v, -1.0, 1.0) * 32767.0); }

// The controller in use: the one touched last, or any other that is connected.
static __weak GCController* g_gone;        // just disconnected, though iOS may still list it

static GCController* CurrentController() {
    GCController* current = GCController.current;
    if (current.extendedGamepad && current != g_gone && [GCController.controllers containsObject:current]) return current;
    for (GCController* c in GCController.controllers)
        if (c.extendedGamepad && c != g_gone) return c;
    return nil;
}

static std::mutex g_pad_lock;
static host::Pad g_pad;

// Always there for the game: without a controller the app holds it still and says so.
host::Pad host::pad() {
    std::lock_guard<std::mutex> l(g_pad_lock);
    Pad p = g_pad;
    p.connected = true;
    return p;
}

// What the start screen reads, and the d-pad for the game: the d-pad's buttons and its axes, the left stick, A and
// the menu buttons.
static start_menu::Raw ReadRaw(GCExtendedGamepad* g) {
    start_menu::Raw r;
    if (!g) return r;
    GCControllerDirectionPad* d = g.dpad;
    r.up = d.up.isPressed, r.down = d.down.isPressed, r.left = d.left.isPressed, r.right = d.right.isPressed;
    r.dpad_x = d.xAxis.value, r.dpad_y = d.yAxis.value;
    r.stick_x = g.leftThumbstick.xAxis.value, r.stick_y = g.leftThumbstick.yAxis.value;
    r.a = g.buttonA.isPressed, r.start = g.buttonMenu.isPressed, r.back = g.buttonOptions.isPressed;
    return r;
}

// How often iOS said that something on the controller changed. Only counted, for the log: nothing depends on it.
static int g_change_calls = 0;

// Writes every change of the d-pad as read, with what iOS reported meanwhile: a direction that is pressed and shows
// no line here never reached the app.
static void LogDpad(const start_menu::Raw& r, const char* where) {
    static start_menu::Raw last;
    static int calls = 0;
    const auto step = [](float v) { return std::lround(v * 4); };   // a quarter of the way is a change
    if (r.up == last.up && r.down == last.down && r.left == last.left && r.right == last.right &&
        step(r.dpad_x) == step(last.dpad_x) && step(r.dpad_y) == step(last.dpad_y)) return;
    last = r;
    fprintf(stderr, "[dpad] %s: up %d down %d left %d right %d, axes x %.2f y %.2f; %d change calls from iOS since the last line\n",
            where, r.up, r.down, r.left, r.right, r.dpad_x, r.dpad_y, g_change_calls - calls);
    calls = g_change_calls;
}

// Reads the controller's state for the game; without a controller, everything is released. Returns the buttons.
// Xbox, PlayStation and MFi controllers all come as an extended gamepad, with the buttons by position.
// Away from the game (active false) everything is released too: iOS does not say what is let go of meanwhile.
// `raw`, if given, gets the reading for the start screen.
static uint32_t SendPad(bool active, start_menu::Raw* raw = nullptr) {
    GCExtendedGamepad* g = active ? CurrentController().extendedGamepad : nil;
    host::Pad p;
    static __weak GCController* last;
    static uint32_t serial = 0;
    if (CurrentController() != last) last = CurrentController(), serial++;
    p.serial = serial;
    const start_menu::Raw r = ReadRaw(g);
    if (raw) *raw = r;
    if (g) {
        p.live = true;
        const auto add = [&p](GCControllerButtonInput* b, uint32_t bit) { if (b.isPressed) p.buttons |= bit; };
        // A direction of the d-pad is its button or its axis, whichever says so.
        const start_menu::Directions d = start_menu::dpad(r);
        if (d.up) p.buttons |= kUp;
        if (d.down) p.buttons |= kDown;
        if (d.left) p.buttons |= kLeft;
        if (d.right) p.buttons |= kRight;
        add(g.buttonA, kA); add(g.buttonB, kB); add(g.buttonX, kX); add(g.buttonY, kY);
        add(g.leftShoulder, kLB); add(g.rightShoulder, kRB);
        add(g.leftThumbstickButton, kLeftStick); add(g.rightThumbstickButton, kRightStick);
        add(g.buttonMenu, kStart); add(g.buttonOptions, kBack);
        // SDL's axes point down.
        const int16_t axes[6] = {Axis(g.leftThumbstick.xAxis.value), Axis(-g.leftThumbstick.yAxis.value),
                                 Axis(g.rightThumbstick.xAxis.value), Axis(-g.rightThumbstick.yAxis.value),
                                 Axis(g.leftTrigger.value), Axis(g.rightTrigger.value)};
        std::copy(axes, axes + 6, p.axes);
    }
    std::lock_guard<std::mutex> l(g_pad_lock);
    g_pad = p;
    return p.buttons;
}

#pragma mark - The game's files

// alice.exe, in any case, in Documents or up to two folders deep (the game's folder is .../bin).
static NSString* FindGame(NSString* folder, int depth) {
    NSFileManager* fm = NSFileManager.defaultManager;
    NSArray<NSString*>* names = [[fm contentsOfDirectoryAtPath:folder error:nil] sortedArrayUsingSelector:@selector(compare:)];
    for (NSString* name in names)
        if ([name caseInsensitiveCompare:kExeName] == NSOrderedSame)
            return [folder stringByAppendingPathComponent:name];
    if (depth == 0) return nil;
    for (NSString* name in names) {
        NSString* path = [folder stringByAppendingPathComponent:name];
        BOOL directory = NO;
        if ([fm fileExistsAtPath:path isDirectory:&directory] && directory)
            if (NSString* found = FindGame(path, depth - 1)) return found;
    }
    return nil;
}

// `name` in `folder` in any case, or nil.
static NSString* Find(NSString* folder, NSString* name) {
    for (NSString* n in [NSFileManager.defaultManager contentsOfDirectoryAtPath:folder error:nil])
        if ([n caseInsensitiveCompare:name] == NSOrderedSame) return [folder stringByAppendingPathComponent:n];
    return nil;
}

// Why this folder cannot be played, or nil: everything that is missing, by name. The translated code fits one
// release of the game only.
static NSString* Problem(NSString* exe) {
    NSString* folder = exe.stringByDeletingLastPathComponent;
    NSMutableArray<NSString*>* missing = [NSMutableArray array];
    NSMutableArray<NSString*>* other = [NSMutableArray array];
    for (NSString* name in [Programs().allKeys sortedArrayUsingSelector:@selector(compare:)]) {
        NSString* path = Find(folder, name);
        if (!path) {
            [missing addObject:[@"bin/" stringByAppendingString:name]];
            continue;
        }
        NSData* data = [NSData dataWithContentsOfFile:path options:NSDataReadingMappedIfSafe error:nil];
        uint8_t hash[CC_SHA256_DIGEST_LENGTH] = {};
        CC_SHA256(data.bytes, (CC_LONG)data.length, hash);
        NSMutableString* text = [NSMutableString string];
        for (uint8_t b : hash) [text appendFormat:@"%02x", b];
        if (![text isEqualToString:Programs()[name]]) {
            fprintf(stderr, "another %s: %s\n", name.UTF8String, text.UTF8String);
            [other addObject:name];
        }
    }
    NSString* base = Find(folder, @"base");
    if (!base) [missing addObject:@"bin/base (the whole folder)"];
    else
        for (NSString* name in @[ @"pak0.pk3", @"pak1_large.pk3", @"pak2.pk3", @"pak3.pk3", @"pak4_english.pk3", @"pak5_mod.pk3",
                                   @"default_pc.cfg", @"INT" ])
            if (!Find(base, name)) [missing addObject:[@"bin/base/" stringByAppendingString:name]];
    if (missing.count)
        return [NSString stringWithFormat:@"Missing: %@.\nCopy the game's whole bin folder again.", [missing componentsJoinedByString:@", "]];
    if (other.count)
        return [NSString stringWithFormat:@"%@: another version than the one this app was made from, or not copied completely. "
                                           "The app needs the Alice that came with Alice: Madness Returns on PC.",
                                          [other componentsJoinedByString:@", "]];
    return nil;
}

#pragma mark - Screen

// The start screen's controls are worked by this app's own reading of the controller. UIKit must neither move a
// focus over them nor press them itself when a controller is used, so they cannot take the focus. Touch still works.
@interface PlainButton : UIButton
@end
@implementation PlainButton
- (BOOL)canBecomeFocused { return NO; }
@end
@interface PlainSwitch : UISwitch
@end
@implementation PlainSwitch
- (BOOL)canBecomeFocused { return NO; }
@end

// GCEventViewController: with its controllerUserInteractionEnabled at NO (the default) the controller's presses do
// not go through UIKit's events and responders at all, only to GameController, which this app reads.
@interface GameViewController : GCEventViewController
- (void)setActive:(bool)active;
@end

static __weak GameViewController* g_controller;
@implementation GameViewController {
    GameView* _game;
    UIStackView* _menu;                    // the start screen, and later the error screen
    UILabel* _title;
    UILabel* _text;
    UIButton* _button;                     // Play, or Check again
    UIStackView* _skipRow;                 // Skip intro videos
    UISwitch* _skipSwitch;
    UILabel* _status;
    int _selected;                         // with the pad: 0 the button, 1 skip intro videos
    start_menu::Menu _pad;                 // moves _selected, from the controller as read on every frame
    NSString* _exe;
    UILabel* _note;
    GCController* _controller;
    uint32_t _buttons;
    bool _active;
    CGSize _pixels;
    bool _started;
    NSString* _problem;
}

- (UIInterfaceOrientationMask)supportedInterfaceOrientations { return UIInterfaceOrientationMaskLandscape; }
- (BOOL)prefersStatusBarHidden { return YES; }
- (BOOL)prefersHomeIndicatorAutoHidden { return NO; }
// With this the home indicator dims and a swipe near an edge first belongs to the game.
- (UIRectEdge)preferredScreenEdgesDeferringSystemGestures { return UIRectEdgeAll; }

- (void)viewDidLoad {
    [super viewDidLoad];
    g_controller = self;
    self.view.backgroundColor = UIColor.blackColor;
    self.controllerUserInteractionEnabled = NO;
    // The same wish in the newer form: controller events for this view go to GameController only.
    if (@available(iOS 18.0, *)) {
        GCEventInteraction* events = [[GCEventInteraction alloc] init];
        events.handledEventTypes = GCUIEventTypeGamepad;
        [self.view addInteraction:events];
    }

    _game = [[GameView alloc] initWithFrame:self.view.bounds];
    _game.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
    _game.userInteractionEnabled = NO;
    CAEAGLLayer* layer = (CAEAGLLayer*)_game.layer;
    layer.opaque = YES;
    layer.drawableProperties = @{kEAGLDrawablePropertyRetainedBacking : @NO,
                                 kEAGLDrawablePropertyColorFormat : kEAGLColorFormatRGBA8};
    g_layer = layer;
    [self.view addSubview:_game];

    _title = [[UILabel alloc] init];
    _title.font = [UIFont systemFontOfSize:28 weight:UIFontWeightBold];
    _title.textColor = UIColor.whiteColor;
    _title.textAlignment = NSTextAlignmentCenter;
    _text = [[UILabel alloc] init];
    _text.font = [UIFont systemFontOfSize:15];
    _text.textColor = [UIColor colorWithWhite:0.85 alpha:1];
    _text.numberOfLines = 0;
    [_text setContentCompressionResistancePriority:UILayoutPriorityDefaultLow forAxis:UILayoutConstraintAxisVertical];
    _button = [PlainButton buttonWithType:UIButtonTypeSystem];
    _button.titleLabel.font = [UIFont systemFontOfSize:22 weight:UIFontWeightSemibold];
    _button.layer.cornerRadius = 10;
    [_button.heightAnchor constraintEqualToConstant:48].active = YES;
    [_button addTarget:self action:@selector(pressButton) forControlEvents:UIControlEventTouchUpInside];
    // A row with a name on the left and a switch on the right.
    const auto row = [self](NSString* name, NSString* key, SEL changed, UISwitch* __strong* control) {
        UILabel* label = [[UILabel alloc] init];
        label.text = name;
        label.font = [UIFont systemFontOfSize:18];
        label.textColor = UIColor.whiteColor;
        *control = [[PlainSwitch alloc] init];
        (*control).on = [NSUserDefaults.standardUserDefaults boolForKey:key];
        [*control addTarget:self action:changed forControlEvents:UIControlEventValueChanged];
        UIStackView* r = [[UIStackView alloc] initWithArrangedSubviews:@[ label, *control ]];
        r.alignment = UIStackViewAlignmentCenter;
        r.layoutMargins = UIEdgeInsetsMake(8, 14, 8, 14);
        r.layoutMarginsRelativeArrangement = YES;
        r.layer.cornerRadius = 10;
        return r;
    };
    _skipRow = row(@"Skip intro videos", kSkipIntroKey, @selector(skipChanged), &_skipSwitch);
    _status = [[UILabel alloc] init];
    _status.font = [UIFont systemFontOfSize:15];
    _status.textColor = [UIColor colorWithWhite:0.7 alpha:1];
    _status.textAlignment = NSTextAlignmentCenter;
    _menu = [[UIStackView alloc] initWithArrangedSubviews:@[ _title, _text, _button, _skipRow, _status ]];
    _menu.axis = UILayoutConstraintAxisVertical;
    _menu.spacing = 14;
    _menu.translatesAutoresizingMaskIntoConstraints = NO;
    [self.view addSubview:_menu];
    _note = [[UILabel alloc] init];
    _note.text = @"Connect a controller";
    _note.font = [UIFont systemFontOfSize:20 weight:UIFontWeightSemibold];
    _note.textColor = UIColor.whiteColor;
    _note.textAlignment = NSTextAlignmentCenter;
    _note.backgroundColor = [UIColor colorWithWhite:0.1 alpha:0.85];
    _note.layer.cornerRadius = 12;
    _note.layer.masksToBounds = YES;
    _note.hidden = YES;
    _note.translatesAutoresizingMaskIntoConstraints = NO;
    [self.view addSubview:_note];
    UILayoutGuide* safe = self.view.safeAreaLayoutGuide;
    NSLayoutConstraint* width = [_menu.widthAnchor constraintEqualToConstant:560];
    width.priority = UILayoutPriorityDefaultHigh;
    [NSLayoutConstraint activateConstraints:@[
        [_menu.centerXAnchor constraintEqualToAnchor:safe.centerXAnchor],
        [_menu.centerYAnchor constraintEqualToAnchor:safe.centerYAnchor],
        [_menu.widthAnchor constraintLessThanOrEqualToAnchor:safe.widthAnchor constant:-40], width,
        [_menu.heightAnchor constraintLessThanOrEqualToAnchor:safe.heightAnchor],
        [_note.centerXAnchor constraintEqualToAnchor:safe.centerXAnchor],
        [_note.topAnchor constraintEqualToAnchor:safe.topAnchor constant:20],
        [_note.widthAnchor constraintEqualToConstant:260],
        [_note.heightAnchor constraintEqualToConstant:48],
    ]];

    NSNotificationCenter* nc = NSNotificationCenter.defaultCenter;
    [nc addObserver:self selector:@selector(controllerConnected:) name:GCControllerDidConnectNotification object:nil];
    [nc addObserver:self selector:@selector(controllerGone:) name:GCControllerDidDisconnectNotification object:nil];
    [nc addObserver:self selector:@selector(controllersChanged) name:GCControllerDidBecomeCurrentNotification object:nil];
    [self check];
    [self controllersChanged];
    CADisplayLink* link = [CADisplayLink displayLinkWithTarget:self selector:@selector(tick)];
    link.preferredFrameRateRange = CAFrameRateRangeMake(60, 60, 60);
    [link addToRunLoop:NSRunLoop.mainRunLoop forMode:NSRunLoopCommonModes];
}

- (void)viewDidLayoutSubviews {
    [super viewDidLayoutSubviews];
    const CGFloat scale = self.view.window.screen.nativeScale;
    if (scale == 0) return;                // not on screen yet
    _game.contentScaleFactor = scale;
    const CGSize pixels = CGSizeMake(std::lround(_game.bounds.size.width * scale), std::lround(_game.bounds.size.height * scale));
    _pixels = pixels;
}

// Looks for the game and shows the start screen accordingly.
- (void)check {
    _exe = FindGame(Documents(), 2);
    _problem = _exe ? Problem(_exe) : nil;
    if (_exe && !_problem) {
        _title.text = @"American McGee's Alice";
        _text.text = nil;
        [_button setTitle:@"Play" forState:UIControlStateNormal];
    } else if (_exe) {
        _title.text = @"The game's files are not complete";
        _text.text = _problem;
        [_button setTitle:@"Check again" forState:UIControlStateNormal];
    } else {
        _title.text = @"Copy the game to this device";
        _text.text = @"This app needs your own copy of American McGee's Alice, the one that came with Alice: Madness "
                      "Returns on PC.\n"
                      "1. On the computer, open the Madness Returns folder, then Alice1.\n"
                      "2. Copy its whole bin folder (with alice.exe and base) into this app: in iTunes or Finder under "
                      "File Sharing, or in the Files app under On My iPhone > Alice 1.\n"
                      "3. When everything is copied, choose Check again.";
        [_button setTitle:@"Check again" forState:UIControlStateNormal];
    }
    _text.hidden = _exe && !_problem;
    [self showSelection];
}

- (void)showSelection {
    const auto colour = [](bool selected) { return [UIColor colorWithWhite:1 alpha:selected ? 0.22 : 0.07]; };
    const bool pad = _controller != nil;   // without a controller there is nothing to select with
    _button.backgroundColor = colour(!pad || _selected == 0);
    _skipRow.backgroundColor = colour(pad && _selected == 1);
}

- (void)pressButton {
    if (_started) return;
    if (!_exe || _problem || ![NSFileManager.defaultManager fileExistsAtPath:_exe]) {
        [self check];
        return;
    }
    if (_pixels.width > 0) [self startGame];
}

- (void)skipChanged {
    const BOOL on = _skipSwitch.on;
    [NSUserDefaults.standardUserDefaults setBool:on forKey:kSkipIntroKey];
    fprintf(stderr, "[intro] skip %s\n", on ? "on" : "off");
}

- (void)startGame {
    _menu.hidden = YES;
    _started = g_started = true;
    [self updatePause];
    g_width = (int)_pixels.width, g_height = (int)_pixels.height;
    // Saves and settings: the game keeps them in its own folder, under user (main.cpp), where the Files app shows them.
    setenv("SCIMITAR_COMPACT_GUEST", "1", 1);                  // the game's memory in the low 2 GB
    setenv("ALICE1_SKIP_INTRO", _skipSwitch.on ? "1" : "0", 1);   // read by main.cpp when the game starts
    fprintf(stderr, "[intro] skip %s\n", _skipSwitch.on ? "on" : "off");
    const std::string exe = _exe.fileSystemRepresentation;
    fprintf(stderr, "starting %s at %dx%d\n", exe.c_str(), g_width.load(), g_height.load());
    std::thread([exe] { host::start_game(exe); }).detach();
}

// Reads the controller at once, outside the frame's reading: when it goes away or the app is left, everything that
// was held is released.
- (void)padChanged {
    _buttons = SendPad(_active);
}

// The start screen, from one reading of the controller: up and down select (d-pad or left stick), A chooses, left and
// right flip a switch, Start (or a lone menu button) is the main button.
- (void)startScreen:(const start_menu::Raw&)raw {
    const start_menu::Result r = _pad.poll(raw, 2);
    const bool other = r.selected != _selected;
    _selected = r.selected;
    if (r.what[0])
        fprintf(stderr, "[start] %s, row %d (d-pad %d%d%d%d axes %.2f %.2f, stick %.2f %.2f, A %d, menu %d%d)\n", r.what, r.selected,
                raw.up, raw.down, raw.left, raw.right, raw.dpad_x, raw.dpad_y, raw.stick_x, raw.stick_y, raw.a, raw.start, raw.back);
    if (other) [self showSelection];
    if (r.main) {
        [self pressButton];
    } else if (r.chosen == 1 || r.side == 1) {
        [_skipSwitch setOn:!_skipSwitch.on animated:YES];
        [self skipChanged];
    }
}

- (void)controllerConnected:(NSNotification*)n {
    if (n.object == g_gone) g_gone = nil;
    [self controllersChanged];
}

- (void)controllerGone:(NSNotification*)n {
    g_gone = n.object;
    [self controllersChanged];
}

// Also runs when another controller becomes the one in use.
- (void)controllersChanged {
    for (GCController* c in GCController.controllers) {
        if (!c.extendedGamepad) continue;
        // Nothing is taken from these calls: they can be missing. The controller is read on every frame, in `tick`.
        c.extendedGamepad.valueChangedHandler = ^(GCExtendedGamepad*, GCControllerElement*) { g_change_calls++; };
        // Home, Share and Menu belong to the game while it runs, where iOS allows it.
        for (GCControllerButtonInput* b in c.physicalInputProfile.allButtons)
            b.preferredSystemGestureState = GCSystemGestureStateDisabled;
    }
    GCController* now = CurrentController();
    if (now != _controller) {
        _controller = now;
        _pad.reset();                      // what is held on another controller is no press
        fprintf(stderr, "[pad] %s\n", now ? (now.vendorName ?: @"controller").UTF8String : "none");
        for (GCController* c in GCController.controllers) {
            GCExtendedGamepad* g = c.extendedGamepad;
            fprintf(stderr, "[pad]   %s (%s)%s: triggers %.3f %.3f, pressed %d %d, shoulders %d %d\n", c.vendorName.UTF8String ?: "?",
                    c.productCategory.UTF8String ?: "?", c == now ? ", in use" : "", g.leftTrigger.value, g.rightTrigger.value,
                    g.leftTrigger.isPressed, g.rightTrigger.isPressed, g.leftShoulder.isPressed, g.rightShoulder.isPressed);
        }
    }
    _status.text = now ? [NSString stringWithFormat:@"Controller: %@", now.vendorName ?: @"connected"]
                       : @"No controller connected. The game needs one.";
    [self showSelection];
    [self updatePause];
    [self padChanged];                     // releases everything that was held when a controller goes away
}

// Runs 60 times a second: reads the controller.
- (void)tick {
    start_menu::Raw raw;
    _buttons = SendPad(_active, &raw);     // read here, on the start screen too: never taken from iOS's change calls
    LogDpad(raw, _started ? "game" : "start screen");
    if (!_started && _active && _controller) [self startScreen:raw];
}

// The game stands still in the background and while there is nothing to play it with.
- (void)updatePause {
    _note.hidden = !_started || _controller != nil;
    const bool pause = !_active || !_controller;
    host::set_active(!pause);
    if (pause) RunSound(false);
    SetPaused(pause);                      // when pausing, returns once the game has stopped using the GPU
    if (!pause && _started) RunSound(true);
}

- (void)setActive:(bool)active {
    _active = active;
    _pad.reset();                          // what was pressed while away is no press
    [self updatePause];
    if (!active) {
        [self padChanged];
        return;
    }
    if (!_started) [self check];           // the game may have been copied in the meantime
    [self padChanged];
}
@end

#pragma mark - App

@interface SceneDelegate : UIResponder <UIWindowSceneDelegate>
@property(nonatomic, strong) UIWindow* window;
@end
@implementation SceneDelegate
- (void)scene:(UIScene*)scene willConnectToSession:(UISceneSession*)session options:(UISceneConnectionOptions*)options {
    self.window = [[UIWindow alloc] initWithWindowScene:(UIWindowScene*)scene];
    self.window.rootViewController = [[GameViewController alloc] init];
    [self.window makeKeyAndVisible];
}
- (void)sceneDidBecomeActive:(UIScene*)scene {
    [AVAudioSession.sharedInstance setActive:YES error:nil];
    [g_controller setActive:true];
}
- (void)sceneWillResignActive:(UIScene*)scene {
    [g_controller setActive:false];
}
// A second wait, should the game have been in the middle of loading: using the GPU after this ends the app.
- (void)sceneDidEnterBackground:(UIScene*)scene {
    [g_controller setActive:false];
}
@end

@interface AppDelegate : UIResponder <UIApplicationDelegate>
@end
@implementation AppDelegate
- (BOOL)application:(UIApplication*)app didFinishLaunchingWithOptions:(NSDictionary*)options {
    app.idleTimerDisabled = YES;
    [NSUserDefaults.standardUserDefaults registerDefaults:@{kSkipIntroKey : @YES}];
    // Playback: sound also with the ring switch on silent.
    NSError* error = nil;
    AVAudioSession* audio = AVAudioSession.sharedInstance;
    if (![audio setCategory:AVAudioSessionCategoryPlayback error:&error] || ![audio setActive:YES error:&error])
        fprintf(stderr, "[audio] session: %s\n", error.localizedDescription.UTF8String);
    [NSNotificationCenter.defaultCenter addObserverForName:AVAudioSessionInterruptionNotification
                                                    object:audio
                                                     queue:NSOperationQueue.mainQueue
                                                usingBlock:^(NSNotification* n) {
        if ([n.userInfo[AVAudioSessionInterruptionTypeKey] unsignedIntegerValue] != AVAudioSessionInterruptionTypeEnded) return;
        [AVAudioSession.sharedInstance setActive:YES error:nil];
        [g_controller setActive:true];
    }];
    return YES;
}
- (UISceneConfiguration*)application:(UIApplication*)app
    configurationForConnectingSceneSession:(UISceneSession*)session
                                   options:(UISceneConnectionOptions*)options {
    UISceneConfiguration* c = [[UISceneConfiguration alloc] initWithName:nil sessionRole:session.role];
    c.delegateClass = SceneDelegate.class;
    return c;
}
@end

int main(int argc, char* argv[]) {
    @autoreleasepool {
        // The log is a file next to the game's folder; the previous one is kept, for crashes.
        if (!isatty(STDERR_FILENO)) {
            NSString* log = LogPath();
            rename(log.fileSystemRepresentation, [log stringByAppendingString:@".old"].fileSystemRepresentation);
            if (freopen(log.fileSystemRepresentation, "w", stdout)) dup2(fileno(stdout), STDERR_FILENO);
            setvbuf(stdout, nullptr, _IOLBF, 0);
        }
        return UIApplicationMain(argc, argv, nil, NSStringFromClass(AppDelegate.class));
    }
}
