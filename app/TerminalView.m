//
//  TerminalView.m
//  iSH
//
//  Created by Theodore Dubois on 11/3/17.
//

#import "ScrollbarView.h"
#import "TerminalView.h"
#import "UserPreferences.h"
#import "UIApplication+OpenURL.h"
#import "NSObject+SaneKVO.h"

#include <math.h>

struct rowcol {
    int row;
    int col;
};

@interface WeakScriptMessageHandler : NSObject <WKScriptMessageHandler>
@property (weak) id <WKScriptMessageHandler> handler;
@end
@implementation WeakScriptMessageHandler
- (instancetype)initWithHandler:(id <WKScriptMessageHandler>)handler {
    if (self = [super init]) {
        self.handler = handler;
    }
    return self;
}
- (void)userContentController:(WKUserContentController *)userContentController didReceiveScriptMessage:(WKScriptMessage *)message {
    [self.handler userContentController:userContentController didReceiveScriptMessage:message];
}
@end

// Selection handle: a 44pt touch target whose grabber (line + knob) marks the
// selection edge. The grabber can sit anywhere inside the box, so at a screen
// edge the box stays fully on screen (reachable) while the knob stays on the
// anchor. Armed (the endpoint taps and relative drags will move): accent
// blue with a thicker knob; idle: lighter and thinner.
@interface TerminalSelectionHandle : UIView
@property (nonatomic, strong) UIView *line;
@property (nonatomic, strong) UIView *knob;
@property (nonatomic) CGPoint anchor; // selection edge, in the superview's coordinates
@property (nonatomic) BOOL armed;
@property (nonatomic) CGFloat grabberX; // grabber centre x in the handle's own coordinates
@end

@implementation TerminalSelectionHandle
- (instancetype)initWithFrame:(CGRect)frame {
    if ((self = [super initWithFrame:frame])) {
        self.backgroundColor = UIColor.clearColor;
        self.userInteractionEnabled = YES;
        _line = [[UIView alloc] init];
        _knob = [[UIView alloc] init];
        [self addSubview:_line];
        [self addSubview:_knob];
        [self setArmed:NO];
    }
    return self;
}
- (void)setArmed:(BOOL)armed {
    _armed = armed;
    CGFloat lineW = armed ? 4 : 3;
    CGFloat knobD = armed ? 18 : 14;
    UIColor *tint = [UIColor.systemBlueColor colorWithAlphaComponent:armed ? 1 : 0.55];
    self.line.backgroundColor = tint;
    self.knob.backgroundColor = tint;
    // Knob centre stays at (x, 33); the line's top (y = 4) marks the edge.
    CGRect lineFrame = CGRectMake(22 - lineW / 2, 4, lineW, 24);
    CGRect knobFrame = CGRectMake(22 - knobD / 2, 33 - knobD / 2, knobD, knobD);
    self.line.frame = lineFrame;
    self.knob.frame = knobFrame;
    self.knob.layer.cornerRadius = knobD / 2;
    [self layoutGrabber];
}
- (void)layoutGrabber {
    // Keep the grabber centred on the anchor column (see setGrabberCenterX:).
    CGFloat x = self.grabberX;
    self.line.center = CGPointMake(x, CGRectGetMidY(self.line.frame));
    self.knob.center = CGPointMake(x, 33);
}
- (void)setGrabberCenterX:(CGFloat)x {
    self.grabberX = x;
    [self layoutGrabber];
}
@end

@interface TerminalView () <UIGestureRecognizerDelegate>

@property (nonatomic) NSMutableArray<UIKeyCommand *> *keyCommands;
@property ScrollbarView *scrollbarView;
@property (nonatomic) BOOL terminalFocused;
@property (nonatomic) BOOL updatingTerminalScroll;

@property (nullable) NSString *markedText;
@property UITextRange *markedRange;
@property UITextRange *selectedRange;

@property (nonatomic, strong, nullable) TerminalSelectionHandle *selectionStartHandle;
@property (nonatomic, strong, nullable) TerminalSelectionHandle *selectionEndHandle;
@property (nonatomic, strong, nullable) UIImpactFeedbackGenerator *selectionHaptic;
@property (nonatomic, strong, nullable) UISelectionFeedbackGenerator *selectionTickFeedback;
// Selection precision: the endpoint ('start'/'end') that taps and relative
// drags move, the relative-drag recogniser, and the finger-to-anchor offset
// kept while a handle is dragged directly (the knob never jumps under the finger).
@property (nonatomic, strong, nullable) NSString *armedEndpoint;
@property (nonatomic, strong, nullable) UIPanGestureRecognizer *selectionNudgePan;
@property (nonatomic) CGPoint handleGrabOffset;
@property (nonatomic) CGPoint nudgeLastTranslation;
@property struct rowcol floatingCursor;
@property CGSize floatingCursorSensitivity;
@property CGSize actualFloatingCursorSensitivity;

@property (nonatomic) BOOL scrollUpdateInFlight;
@property (nonatomic) CGFloat pendingScrollTop;
@property (nonatomic) BOOL wheelMode;                 // guest owns the screen (mouse reporting on)
@property (nonatomic, strong, nullable) UIPanGestureRecognizer *wheelPan;
@property (nonatomic) CGFloat wheelPanLastY;
@property (nonatomic) CGFloat pendingWheelDelta;
@property (nonatomic) BOOL wheelUpdateInFlight;
@property (nonatomic, strong, nullable) CADisplayLink *autoscrollLink;
@property (nonatomic) CGPoint autoscrollPoint;
@property (nonatomic) CGFloat autoscrollVelocity;
@property (nonatomic, strong, nullable) NSString *autoscrollEndpoint; // "start"/"end" during handle drags, nil during finger drags
@property (nonatomic, strong, nullable) UILabel *outputPill;
@property (nonatomic, strong, nullable) UILabel *clipboardToast;
@property (nonatomic) CGFloat pinchBaseFontSize;
@property (nonatomic) BOOL selectionDragMode;
@property (nonatomic, strong, nullable) NSTimer *longPressHoldTimer;
@property (nonatomic) CGPoint selectionGestureStart;
@property (nonatomic, strong, nullable) UIEditMenuInteraction *pasteEditMenu API_AVAILABLE(ios(16.0));
@property (nonatomic, strong, nullable) UIViewPropertyAnimator *toastAnimator;

@end


@implementation TerminalView
@synthesize inputDelegate;
@synthesize tokenizer;
@synthesize canBecomeFirstResponder;

- (void)awakeFromNib {
    [super awakeFromNib];
    self.inputAssistantItem.leadingBarButtonGroups = @[];
    self.inputAssistantItem.trailingBarButtonGroups = @[];

    ScrollbarView *scrollbarView = self.scrollbarView = [[ScrollbarView alloc] initWithFrame:self.bounds];
    scrollbarView.delegate = self;
    scrollbarView.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
    scrollbarView.bounces = NO;
    scrollbarView.contentInsetAdjustmentBehavior = UIScrollViewContentInsetAdjustmentNever;
    // The app draws its own draggable scrubber; the system indicator would be
    // a second, non-draggable scrollbar.
    scrollbarView.showsVerticalScrollIndicator = NO;
    scrollbarView.showsHorizontalScrollIndicator = NO;
    self.clipsToBounds = YES;
    [self addSubview:scrollbarView];
#if USE_XTERM_RENDERER
    UILongPressGestureRecognizer *selectionGesture = [[UILongPressGestureRecognizer alloc] initWithTarget:self action:@selector(selectTerminalText:)];
    selectionGesture.delegate = self;
    [self addGestureRecognizer:selectionGesture];
    UIPinchGestureRecognizer *fontPinch = [[UIPinchGestureRecognizer alloc] initWithTarget:self action:@selector(pinchedFontSize:)];
    fontPinch.delegate = self;
    [self addGestureRecognizer:fontPinch];
    UITapGestureRecognizer *doubleTap = [[UITapGestureRecognizer alloc] initWithTarget:self action:@selector(doubleTapped:)];
    doubleTap.numberOfTapsRequired = 2;
    doubleTap.delegate = self;
    [self addGestureRecognizer:doubleTap];
    UITapGestureRecognizer *singleTap = [[UITapGestureRecognizer alloc] initWithTarget:self action:@selector(singleTapped:)];
    [singleTap requireGestureRecognizerToFail:doubleTap];
    singleTap.delegate = self;
    [self addGestureRecognizer:singleTap];
    // Finger pans become mouse wheel events while a guest program owns the
    // screen (mouse reporting on, e.g. inside tmux). Disabled otherwise.
    UIPanGestureRecognizer *wheelPan = [[UIPanGestureRecognizer alloc] initWithTarget:self action:@selector(wheelPanned:)];
    wheelPan.delegate = self;
    wheelPan.enabled = NO;
    [self addGestureRecognizer:wheelPan];
    self.wheelPan = wheelPan;
    // Relative drag of the armed selection endpoint: one finger anywhere moves
    // the endpoint by 1.5x its motion in cell units (see nudgePanned:).
    UIPanGestureRecognizer *selectionNudgePan = [[UIPanGestureRecognizer alloc] initWithTarget:self action:@selector(nudgePanned:)];
    selectionNudgePan.delegate = self;
    selectionNudgePan.enabled = NO;
    [self addGestureRecognizer:selectionNudgePan];
    self.selectionNudgePan = selectionNudgePan;
#endif

    UserPreferences *prefs = UserPreferences.shared;
    [prefs observe:@[@"capsLockMapping", @"optionMapping", @"backtickMapEscape", @"overrideControlSpace"]
           options:0 owner:self usingBlock:^(typeof(self) self) {
        dispatch_async(dispatch_get_main_queue(), ^{
            self->_keyCommands = nil;
        });
    }];
    [prefs observe:@[@"colorScheme", @"fontFamily", @"fontSize", @"theme", @"cursorStyle", @"blinkCursor"]
           options:0 owner:self usingBlock:^(typeof(self) self) {
        dispatch_async(dispatch_get_main_queue(), ^{
            [self _updateStyle];
        });
    }];

    self.markedRange = [UITextRange new];
    self.selectedRange = [UITextRange new];

    NSNotificationCenter *center = NSNotificationCenter.defaultCenter;
    [center addObserver:self
               selector:@selector(applicationDidBecomeActive:)
                   name:UIApplicationDidBecomeActiveNotification
                 object:UIApplication.sharedApplication];
    [center addObserver:self
               selector:@selector(applicationWillResignActive:)
                   name:UIApplicationWillResignActiveNotification
                 object:UIApplication.sharedApplication];
}

- (void)dealloc {
    [NSNotificationCenter.defaultCenter removeObserver:self];
    self.terminal = nil;
}

- (void)observeValueForKeyPath:(NSString *)keyPath ofObject:(id)object change:(NSDictionary<NSKeyValueChangeKey,id> *)change context:(void *)context {
    if (object == _terminal) {
        if (_terminal.loaded) {
            [self installTerminalView];
            [self _updateStyle];
        }
    }
}

static NSString *const HANDLERS[] = {@"syncFocus", @"focus", @"newScrollHeight", @"newScrollTop", @"openLink", @"selectionRect", @"newOutput", @"setWheelMode", @"selectionTick"};

// JSON string literal (quotes, backslashes and control characters escaped),
// safe to inline into evaluateJavaScript.
static NSString *TerminalJSONString(NSString *string) {
    NSData *data = [NSJSONSerialization dataWithJSONObject:string options:NSJSONWritingFragmentsAllowed error:nil];
    NSString *json = data ? [[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding] : nil;
    return json ?: @"\"\"";
}

- (void)setTerminal:(Terminal *)terminal {
    if (_terminal) {
        [_terminal removeObserver:self forKeyPath:@"loaded"];
        [self uninstallTerminalView];
    }

    _terminal = terminal;
    if (_terminal == nil)
        return;
    [self _updateStyle];
    [_terminal addObserver:self forKeyPath:@"loaded" options:NSKeyValueObservingOptionInitial context:nil];
    [self installTerminalView];
}

- (void)installTerminalView {
    UIView *superview = self.terminal.webView.superview;
    if (superview != nil) {
        NSAssert(superview == self.scrollbarView, @"installing terminal that is already installed elsewhere");
        return;
    }

    WKWebView *webView = _terminal.webView;
    if (_terminal.loaded)
        _terminal.enableVoiceOverAnnounce = YES;
    webView.scrollView.scrollEnabled = NO;
    webView.scrollView.delaysContentTouches = NO;
    webView.scrollView.canCancelContentTouches = NO;
    webView.scrollView.panGestureRecognizer.enabled = NO;
    id <WKScriptMessageHandler> handler = [[WeakScriptMessageHandler alloc] initWithHandler:self];
    for (int i = 0; i < sizeof(HANDLERS)/sizeof(HANDLERS[0]); i++) {
        [webView.configuration.userContentController addScriptMessageHandler:handler name:HANDLERS[i]];
    }
    webView.frame = self.bounds;
    self.opaque = webView.opaque = NO;
    webView.backgroundColor = UIColor.clearColor;
    webView.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;

    self.scrollbarView.contentView = webView;
    [self.scrollbarView addSubview:webView];
}

- (void)uninstallTerminalView {
    // remove old terminal
    UIView *superview = _terminal.webView.superview;
    if (superview != self.scrollbarView) {
        NSAssert(superview == nil, @"uninstalling terminal that is installed elsewhere");
        return;
    }

    [_terminal.webView removeFromSuperview];
    self.scrollbarView.contentView = nil;
    for (int i = 0; i < sizeof(HANDLERS)/sizeof(HANDLERS[0]); i++) {
        [_terminal.webView.configuration.userContentController removeScriptMessageHandlerForName:HANDLERS[i]];
    }
    _terminal.enableVoiceOverAnnounce = NO;
}

#pragma mark Styling

- (void)_updateStyle {
    NSAssert(NSThread.isMainThread, @"This method needs to be called on the main thread");
    UserPreferences *prefs = [UserPreferences shared];
    Palette *palette = prefs.palette;
    if (self.overrideAppearance != OverrideAppearanceNone) {
        palette = self.overrideAppearance == OverrideAppearanceLight ? prefs.theme.lightPalette : prefs.theme.darkPalette;
    }
    UIColor *backgroundColor = [[UIColor alloc] ish_initWithHexString:palette.backgroundColor];
    self.backgroundColor = backgroundColor;
    self.scrollbarView.backgroundColor = backgroundColor;
    if (_overrideFontSize == prefs.fontSize.doubleValue)
        _overrideFontSize = 0;
    NSMutableDictionary<NSString *, id> *themeInfo = [@{
        @"fontFamily": prefs.fontFamily,
        @"fontSize": @(self.effectiveFontSize),
        @"foregroundColor": palette.foregroundColor,
        @"backgroundColor": palette.backgroundColor,
        @"cursorColor": palette.cursorColor ?: palette.foregroundColor,
        @"blinkCursor": @(prefs.blinkCursor),
        @"cursorShape": prefs.htermCursorShape,
    } mutableCopy];
    if (palette.colorPaletteOverrides) {
        themeInfo[@"colorPaletteOverrides"] = palette.colorPaletteOverrides;
    }
    NSString *json = [[NSString alloc] initWithData:[NSJSONSerialization dataWithJSONObject:themeInfo options:0 error:nil] encoding:NSUTF8StringEncoding];
    self.terminal.bootstrapStyleJSON = json;
    if (!self.terminal.loaded)
        return;
    [self.terminal.webView evaluateJavaScript:[NSString stringWithFormat:@"exports.updateStyle(%@)", json] completionHandler:^(id result, NSError *error){
        [self updateFloatingCursorSensitivity];
    }];
}

- (void)setOverrideFontSize:(CGFloat)overrideFontSize {
    _overrideFontSize = overrideFontSize;
    [self _updateStyle];
}

- (void)setOverrideAppearance:(enum OverrideAppearance)overrideAppearance {
    _overrideAppearance = overrideAppearance;
    [self _updateStyle];
}

- (CGFloat)effectiveFontSize {
    if (self.overrideFontSize != 0)
        return self.overrideFontSize;
    return UserPreferences.shared.fontSize.doubleValue;
}

#pragma mark Focus and scrolling

- (BOOL)terminalShouldRenderFocused {
    if (self.window == nil)
        return NO;
    if (@available(iOS 13.0, *))
        return self.window.windowScene.activationState == UISceneActivationStateForegroundActive;
    return UIApplication.sharedApplication.applicationState == UIApplicationStateActive;
}

- (void)syncTerminalRenderFocus {
    self.terminalFocused = self.terminalShouldRenderFocused;
}

- (void)setTerminalFocused:(BOOL)terminalFocused {
    _terminalFocused = terminalFocused;
    NSString *script = terminalFocused ? @"exports.setFocused(true)" : @"exports.setFocused(false)";
    [self.terminal.webView evaluateJavaScript:script completionHandler:nil];
}

- (BOOL)becomeFirstResponder {
    [self syncTerminalRenderFocus];
    [self reloadInputViews];
    return [super becomeFirstResponder];
}
- (BOOL)resignFirstResponder {
    [self syncTerminalRenderFocus];
    return [super resignFirstResponder];
}
- (void)windowDidBecomeKey:(NSNotification *)notif {
    [self syncTerminalRenderFocus];
}
- (void)windowDidResignKey:(NSNotification *)notif {
    [self syncTerminalRenderFocus];
}
- (void)applicationDidBecomeActive:(NSNotification *)notif {
    [self syncTerminalRenderFocus];
}
- (void)applicationWillResignActive:(NSNotification *)notif {
    self.terminalFocused = NO;
}

- (IBAction)loseFocus:(id)sender {
    [self resignFirstResponder];
}

- (void)willMoveToWindow:(UIWindow *)newWindow {
    NSNotificationCenter *center = NSNotificationCenter.defaultCenter;
    if (self.window != nil) {
        [center removeObserver:self
                          name:UIWindowDidBecomeKeyNotification
                        object:self.window];
        [center removeObserver:self
                          name:UIWindowDidResignKeyNotification
                        object:self.window];
    }
    if (newWindow != nil) {
        [center addObserver:self
                   selector:@selector(windowDidBecomeKey:)
                       name:UIWindowDidBecomeKeyNotification
                     object:newWindow];
        [center addObserver:self
                   selector:@selector(windowDidResignKey:)
                       name:UIWindowDidResignKeyNotification
                     object:newWindow];
    }
}

- (void)userContentController:(WKUserContentController *)userContentController didReceiveScriptMessage:(WKScriptMessage *)message {
    if ([message.name isEqualToString:@"syncFocus"]) {
        [self syncTerminalRenderFocus];
    } else if ([message.name isEqualToString:@"focus"]) {
        if (!self.isFirstResponder) {
            [self becomeFirstResponder];
        }
    } else if ([message.name isEqualToString:@"newScrollHeight"]) {
        if (![message.body isKindOfClass:NSNumber.class])
            return;
        CGFloat newHeight = [message.body doubleValue];
        if (!isfinite(newHeight) || newHeight < 0)
            return;
        self.updatingTerminalScroll = YES;
        self.scrollbarView.contentSize = CGSizeMake(0, newHeight);
        self.updatingTerminalScroll = NO;
    } else if ([message.name isEqualToString:@"newScrollTop"]) {
        if (![message.body isKindOfClass:NSNumber.class])
            return;
        CGFloat newOffset = [message.body doubleValue];
        if (!isfinite(newOffset) || newOffset < 0)
            return;
        newOffset = MIN(newOffset, MAX(0, self.scrollbarView.contentSize.height - self.scrollbarView.bounds.size.height));
        if (self.scrollbarView.contentOffset.y == newOffset)
            return;
        self.updatingTerminalScroll = YES;
        [self.scrollbarView setContentOffset:CGPointMake(0, newOffset) animated:NO];
        self.updatingTerminalScroll = NO;
    } else if ([message.name isEqualToString:@"openLink"]) {
        if ([message.body isKindOfClass:NSString.class])
            [UIApplication openURL:message.body];
        } else if ([message.name isEqualToString:@"selectionRect"]) {
        [self updateSelectionHandles:[message.body isKindOfClass:NSDictionary.class] ? message.body : nil];
    } else if ([message.name isEqualToString:@"newOutput"]) {
        [self showOutputPill];
    } else if ([message.name isEqualToString:@"selectionTick"]) {
        // The relative drag moved the endpoint by a cell: a light tick, so
        // precision does not need the eyes.
        if (self.selectionTickFeedback == nil)
            self.selectionTickFeedback = [[UISelectionFeedbackGenerator alloc] init];
        [self.selectionTickFeedback selectionChanged];
    } else if ([message.name isEqualToString:@"setWheelMode"]) {
        // A guest program owns scrolling — mouse reporting on (tmux `mouse on`,
        // vim mouse=a, htop) or the alternate screen without scrollback (less,
        // man): finger pans must reach the guest as wheel events / cursor keys
        // instead of scrolling the native scrollview (see wheelPanned:). The
        // frontend decides from xterm.js's own mode state (syncModes).
        self.wheelMode = [message.body isKindOfClass:NSNumber.class] && [message.body boolValue];
        [self syncWheelMode];
    }
}

- (void)scrollViewDidScroll:(UIScrollView *)scrollView {
    // Terminal output updates the indicator, not the user's scroll position.
    if (self.updatingTerminalScroll)
        return;
    self.pendingScrollTop = scrollView.contentOffset.y;
    if (scrollView.contentOffset.y >= scrollView.contentSize.height - scrollView.bounds.size.height - 1)
        [self hideOutputPill];
    if (!self.scrollUpdateInFlight)
        [self flushScrollUpdate];
}

// Keep at most one scroll update in flight: during fast flicks, unthrottled
// evaluateJavaScript calls queue up and the canvas lags badly behind the
// native momentum. The newest offset always wins.
- (void)flushScrollUpdate {
    if (self.terminal == nil || self.terminal.webView == nil)
        return;
    self.scrollUpdateInFlight = YES;
    CGFloat top = self.pendingScrollTop;
    __weak typeof(self) weakSelf = self;
    [self.terminal.webView evaluateJavaScript:[NSString stringWithFormat:@"exports.newScrollTop(%f)", top] completionHandler:^(id result, NSError *error) {
        weakSelf.scrollUpdateInFlight = NO;
        if (weakSelf.pendingScrollTop != top)
            [weakSelf flushScrollUpdate];
    }];
}

// ── Guest-owned screen: finger pan → mouse wheel ───────────────────────
// While the guest enables mouse reporting (tmux `mouse on`, vim mouse=a),
// the terminal is in alternate-screen land with no scrollback to pan, so
// the scroll view is disabled and this pan recognizer translates drags
// into wheel deltas for the webview bridge (exports.nativeWheel), which
// synthesizes SGR mouse sequences into the pty input.
- (void)syncWheelMode {
    // While an endpoint is armed, drags move it instead of scrolling.
    BOOL armed = self.armedEndpoint != nil;
    self.wheelPan.enabled = self.wheelMode && !self.selectionDragMode && !armed;
    self.scrollbarView.scrollEnabled = !self.wheelMode && !armed;
}

- (void)wheelPanned:(UIPanGestureRecognizer *)gesture {
    if (!self.wheelMode || self.selectionDragMode || self.terminal == nil || self.terminal.webView == nil)
        return;
    if (gesture.state == UIGestureRecognizerStateBegan)
        self.wheelPanLastY = 0;
    if (gesture.state != UIGestureRecognizerStateChanged && gesture.state != UIGestureRecognizerStateEnded)
        return;
    CGFloat translation = [gesture translationInView:self].y;
    CGFloat delta = translation - self.wheelPanLastY;
    self.wheelPanLastY = translation;
    if (delta == 0)
        return;
    self.pendingWheelDelta += delta;
    if (!self.wheelUpdateInFlight)
        [self flushWheelUpdate];
}

// Same one-in-flight coalescing as flushScrollUpdate: newest accumulated
// delta wins. JS quantizes deltas into whole wheel ticks and carries the
// remainder, so coalescing loses nothing.
- (void)flushWheelUpdate {
    if (self.terminal == nil || self.terminal.webView == nil)
        return;
    self.wheelUpdateInFlight = YES;
    CGFloat delta = self.pendingWheelDelta;
    self.pendingWheelDelta = 0;
    CGPoint loc = [self.wheelPan locationInView:self.terminal.webView];
    __weak typeof(self) weakSelf = self;
    [self.terminal.webView evaluateJavaScript:[NSString stringWithFormat:@"exports.nativeWheel(%f, %f, %f)", delta, loc.x, loc.y] completionHandler:^(id result, NSError *error) {
        weakSelf.wheelUpdateInFlight = NO;
        if (weakSelf.pendingWheelDelta != 0)
            [weakSelf flushWheelUpdate];
    }];
}

- (void)setKeyboardAppearance:(UIKeyboardAppearance)keyboardAppearance {
    BOOL needsFirstResponderDance = self.isFirstResponder && _keyboardAppearance != keyboardAppearance;
    if (needsFirstResponderDance) {
        [self resignFirstResponder];
    }
    _keyboardAppearance = keyboardAppearance;
    if (needsFirstResponderDance) {
        [self becomeFirstResponder];
    }
    if (keyboardAppearance == UIKeyboardAppearanceLight) {
        self.scrollbarView.indicatorStyle = UIScrollViewIndicatorStyleBlack;
    } else {
        self.scrollbarView.indicatorStyle = UIScrollViewIndicatorStyleWhite;
    }
}

#pragma mark Keyboard Input

// implementing these makes a keyboard pop up when this view is first responder

- (void)insertText:(NSString *)text {
    self.markedText = nil;

    if (self.controlKey.highlighted)
        self.controlKey.selected = YES;
    if (self.controlKey.selected) {
        if (!self.controlKey.highlighted)
            self.controlKey.selected = NO;
        if (text.length == 1)
            return [self insertControlChar:[text characterAtIndex:0]];
    }

    text = [text stringByReplacingOccurrencesOfString:@"\n" withString:@"\r"];
    NSData *data = [text dataUsingEncoding:NSUTF8StringEncoding];
    [self.terminal sendInput:data];
}

- (void)insertControlChar:(char)ch {
    if (strchr(controlKeys, ch) != NULL) {
        if (ch == ' ') ch = '\0';
        if (ch == '2') ch = '@';
        if (ch == '6') ch = '^';
        if (ch != '\0')
            ch = toupper(ch) ^ 0x40;
        [self.terminal sendInput:[NSData dataWithBytes:&ch length:1]];
    }
}

- (void)deleteBackward {
    [self insertText:@"\x7f"];
}

- (BOOL)hasText {
    return YES; // it's always ok to send a "delete"
}

#pragma mark IME Input and Selection

- (void)setMarkedText:(nullable NSString *)markedText selectedRange:(NSRange)selectedRange {
    self.markedText = markedText;
}

- (void)unmarkText {
    [self insertText:self.markedText];
}

- (UITextRange *)markedTextRange {
    if (self.markedText != nil)
        return self.markedRange;
    return nil;
}

// The only reason to have this selected range is to prevent the "speak selection" context action from failing to get the current selection and falling back on calling copy:. It doesn't even have to work, it seems...

- (UITextRange *)selectedTextRange {
    return self.selectedRange;
}

- (NSString *)textInRange:(UITextRange *)range {
    if (range == self.markedRange)
        return self.markedText;
    if (range == self.selectedRange)
        return @"";
    return nil;
}

- (id)insertDictationResultPlaceholder {
    return @"";
}
- (void)removeDictationResultPlaceholder:(id)placeholder willInsertResult:(BOOL)willInsertResult {
}

#pragma mark Keyboard Actions

- (void)paste:(id)sender {
    NSString *string = UIPasteboard.generalPasteboard.string;
    if (string == nil || string.length == 0)
        return;
    // Through the frontend, so DECSET 2004 (bracketed paste) wraps the text:
    // shells and editors then treat it as a paste instead of typed keystrokes
    // (bash runs pasted lines one by one, vim re-indents each deeper otherwise).
    if (self.terminal.loaded && self.terminal.webView != nil) {
        NSString *script = [NSString stringWithFormat:@"exports.paste(%@)", TerminalJSONString(string)];
        [self.terminal.webView evaluateJavaScript:script completionHandler:nil];
        return;
    }
    [self insertText:string];
}

#pragma mark - Selection handles and auto-copy

- (TerminalSelectionHandle *)selectionHandleView {
    // 44pt touch target, small visual: grabber line + knob at the bottom-center.
    TerminalSelectionHandle *handle = [[TerminalSelectionHandle alloc] initWithFrame:CGRectMake(0, 0, 44, 44)];
    UIPanGestureRecognizer *pan = [[UIPanGestureRecognizer alloc] initWithTarget:self action:@selector(dragSelectionHandle:)];
    [handle addGestureRecognizer:pan];
    return handle;
}

// Keeps the whole 44pt box on screen (so it stays grabbable at the edges) and
// moves the grabber inside the box so the knob stays on the anchor.
- (void)positionHandle:(TerminalSelectionHandle *)handle anchor:(CGPoint)anchor {
    CGFloat left = MAX(0, MIN(self.bounds.size.width - 44, anchor.x - 22));
    CGFloat top = MAX(0, MIN(self.bounds.size.height - 44, anchor.y));
    handle.frame = CGRectMake(left, top, 44, 44);
    handle.anchor = anchor;
    [handle setGrabberCenterX:anchor.x - left];
}

// Arms an endpoint: taps and relative drags move it; it is drawn highlighted.
// While armed, one-finger drags move the endpoint instead of scrolling (the
// view follows the endpoint), so scrolling gestures are turned off.
- (void)armEndpoint:(nullable NSString *)endpoint {
    self.armedEndpoint = endpoint;
    self.selectionStartHandle.armed = [endpoint isEqualToString:@"start"];
    self.selectionEndHandle.armed = [endpoint isEqualToString:@"end"];
    self.selectionNudgePan.enabled = endpoint != nil;
    if (endpoint != nil) {
        self.scrollbarView.scrollEnabled = NO;
        self.wheelPan.enabled = NO;
    } else {
        self.scrollbarView.scrollEnabled = !self.wheelMode;
        self.wheelPan.enabled = self.wheelMode && !self.selectionDragMode;
    }
    if (endpoint != nil && self.terminal.webView != nil)
        [self.terminal.webView evaluateJavaScript:[NSString stringWithFormat:@"exports.setActiveEndpoint('%@'); exports.loupeForEndpoint('%@')", endpoint, endpoint] completionHandler:nil];
}

- (void)updateSelectionHandles:(NSDictionary *)info {
    if (info == nil) {
        [self.selectionStartHandle removeFromSuperview];
        [self.selectionEndHandle removeFromSuperview];
        self.selectionStartHandle = nil;
        self.selectionEndHandle = nil;
        [self armEndpoint:nil];
        return;
    }
    if (self.selectionStartHandle == nil) {
        self.selectionStartHandle = [self selectionHandleView];
        [self addSubview:self.selectionStartHandle];
        self.selectionEndHandle = [self selectionHandleView];
        [self addSubview:self.selectionEndHandle];
        if (self.selectionHaptic == nil)
            self.selectionHaptic = [[UIImpactFeedbackGenerator alloc] initWithStyle:UIImpactFeedbackStyleLight];
        if (self.armedEndpoint != nil)
            [self armEndpoint:self.armedEndpoint];
    }
    CGFloat cellHeight = [info[@"cellHeight"] doubleValue];
    NSNumber *sx = info[@"sx"], *sy = info[@"sy"], *ex = info[@"ex"], *ey = info[@"ey"];
    if (sx == nil || sy == nil || ex == nil || ey == nil || cellHeight <= 0)
        return;
    WKWebView *webView = self.terminal.webView;
    CGPoint start = [webView convertPoint:CGPointMake(sx.doubleValue, sy.doubleValue + cellHeight) toView:self];
    CGPoint end = [webView convertPoint:CGPointMake(ex.doubleValue, ey.doubleValue + cellHeight) toView:self];
    // The grabber line's top (handle top + 4) sits at the selection edge.
    [self positionHandle:self.selectionStartHandle anchor:CGPointMake(start.x, start.y)];
    [self positionHandle:self.selectionEndHandle anchor:CGPointMake(end.x, end.y)];
}
- (void)dragSelectionHandle:(UIPanGestureRecognizer *)gesture {
    if (gesture.view == nil)
        return;
    BOOL isStart = gesture.view == self.selectionStartHandle;
    NSString *side = isStart ? @"start" : @"end";
    TerminalSelectionHandle *handle = isStart ? self.selectionStartHandle : self.selectionEndHandle;
    CGPoint finger = [gesture locationInView:self.terminal.webView];
    if (gesture.state == UIGestureRecognizerStateBegan) {
        // Grab offset: the anchor keeps its distance from the finger instead
        // of jumping under it, so the finger never covers the knob.
        CGPoint anchorInWeb = [self.terminal.webView convertPoint:handle.anchor fromView:self];
        self.handleGrabOffset = CGPointMake(anchorInWeb.x - finger.x, anchorInWeb.y - finger.y);
        [self armEndpoint:side];
    }
    if (gesture.state == UIGestureRecognizerStateBegan || gesture.state == UIGestureRecognizerStateChanged) {
        CGPoint anchor = CGPointMake(finger.x + self.handleGrabOffset.x, finger.y + self.handleGrabOffset.y);
        [self.terminal.webView evaluateJavaScript:[NSString stringWithFormat:@"exports.updateLoupe(%f,%f,{x:%f,y:%f})", anchor.x, anchor.y, finger.x, finger.y] completionHandler:nil];
        [self updateAutoscrollForPoint:[gesture locationInView:self] endpoint:side];
        NSString *script = [NSString stringWithFormat:@"exports.moveSelectionEndpoint('%@',%f,%f)", side, anchor.x, anchor.y];
        [self.terminal.webView evaluateJavaScript:script completionHandler:nil];
    } else {
        // Restore per the current mode: tmux/vim mouse mode keeps the scroll
        // view off (pan = wheel events), normal mode re-enables panning —
        // unless the endpoint stays armed (a relative drag then moves it).
        self.scrollbarView.scrollEnabled = !self.wheelMode && self.armedEndpoint == nil;
        [self hideSelectionLoupe];
        [self stopAutoscroll];
        if (gesture.state == UIGestureRecognizerStateEnded)
            [self copySelectionToPasteboard];
    }
}

// Relative drag of the armed endpoint (see armEndpoint:). Deltas are passed to
// the bridge incrementally; it applies the 1.5x gain in cell units, follows
// the endpoint into our scrollback, or scrolls a guest-owned window while
// capturing the lines that leave the screen.
- (void)nudgePanned:(UIPanGestureRecognizer *)gesture {
    NSString *which = self.armedEndpoint;
    if (which == nil || self.terminal.webView == nil)
        return;
    CGPoint translation = [gesture translationInView:self.terminal.webView];
    if (gesture.state == UIGestureRecognizerStateBegan) {
        self.nudgeLastTranslation = CGPointZero;
        if (self.selectionTickFeedback == nil)
            self.selectionTickFeedback = [[UISelectionFeedbackGenerator alloc] init];
        [self.selectionTickFeedback prepare];
        [self.terminal.webView evaluateJavaScript:[NSString stringWithFormat:@"exports.beginNudge('%@')", which] completionHandler:nil];
    }
    if (gesture.state == UIGestureRecognizerStateBegan || gesture.state == UIGestureRecognizerStateChanged) {
        CGPoint delta = CGPointMake(translation.x - self.nudgeLastTranslation.x, translation.y - self.nudgeLastTranslation.y);
        self.nudgeLastTranslation = translation;
        NSString *script = [NSString stringWithFormat:@"exports.nudgeSelection('%@',%f,%f); exports.loupeForEndpoint('%@')", which, delta.x, delta.y, which];
        [self.terminal.webView evaluateJavaScript:script completionHandler:nil];
    } else {
        [self.terminal.webView evaluateJavaScript:@"exports.endNudge()" completionHandler:nil];
        [self hideSelectionLoupe];
        if (gesture.state == UIGestureRecognizerStateEnded)
            [self copySelectionToPasteboard];
    }
}

- (void)copySelectionToPasteboard {
    __weak typeof(self) weakSelf = self;
    [self.terminal.webView evaluateJavaScript:@"exports.copy()" completionHandler:^(id result, NSError *error) {
        if (error != nil || ![result isKindOfClass:NSString.class] || [result length] == 0) {
            NSLog(@"[selection] copy failed err=%@ result=%@", error, [result class]);
            return;
        }
        UIPasteboard.generalPasteboard.string = result;
        NSLog(@"[selection] auto-copied %lu chars", (unsigned long)[result length]);
        [weakSelf showCopyToastWithLength:[result length]];
        [weakSelf.selectionHaptic prepare];
        [weakSelf.selectionHaptic impactOccurred];
        [weakSelf hidePasteMenu];
    }];
}

- (BOOL)canPerformAction:(SEL)action withSender:(id)sender {
    if (action == @selector(paste:))
        return UIPasteboard.generalPasteboard.hasStrings;
    return [super canPerformAction:action withSender:sender];
}

- (void)loupeTrackGesturePoint:(CGPoint)pointInWebView {
    // The loupe is rendered inside the web page (canvas-to-canvas): WebKit's
    // snapshot APIs deliver too late during gesture tracking to be useful.
    [self.terminal.webView evaluateJavaScript:[NSString stringWithFormat:@"exports.updateLoupe(%f,%f)", pointInWebView.x, pointInWebView.y] completionHandler:nil];
}

- (void)hideSelectionLoupe {
    [self.terminal.webView evaluateJavaScript:@"exports.hideLoupe()" completionHandler:nil];
}

#pragma mark - Tap gestures (manual keyboard control)

- (BOOL)tapIsOnSelectionHandle:(CGPoint)pointInSelf {
    // Array literals throw on nil; check each handle explicitly.
    if (self.selectionStartHandle != nil && CGRectContainsPoint(self.selectionStartHandle.frame, pointInSelf))
        return YES;
    if (self.selectionEndHandle != nil && CGRectContainsPoint(self.selectionEndHandle.frame, pointInSelf))
        return YES;
    return NO;
}

- (void)doubleTapped:(UITapGestureRecognizer *)gesture {
    // The only automatic-free keyboard control: double tap toggles it.
    if (self.isFirstResponder) {
        [self resignFirstResponder];
    } else {
        [self becomeFirstResponder];
    }
}

- (void)singleTapped:(UITapGestureRecognizer *)gesture {
    CGPoint pointInSelf = [gesture locationInView:self];
    if (!self.terminal.loaded || self.terminal.webView == nil)
        return;
    // Selection mode: a tap on a handle arms that endpoint (tap again to
    // disarm), a tap inside the selection clears it, a tap anywhere else moves
    // the nearest endpoint to that cell (taps are exact: no finger covers the
    // target). It never touches the keyboard (double tap does).
    if (self.selectionStartHandle != nil) {
        BOOL onStart = CGRectContainsPoint(self.selectionStartHandle.frame, pointInSelf);
        BOOL onEnd = CGRectContainsPoint(self.selectionEndHandle.frame, pointInSelf);
        if (onStart || onEnd) {
            NSString *side = onStart ? @"start" : @"end";
            [self.selectionHaptic prepare];
            [self.selectionHaptic impactOccurred];
            [self armEndpoint:[self.armedEndpoint isEqualToString:side] ? nil : side];
            return;
        }
        CGPoint pointInWebView = [gesture locationInView:self.terminal.webView];
        NSString *script = [NSString stringWithFormat:@"(function(){var r=exports.extendSelectionToCell(%f,%f); return r === null ? 'none' : r;})()", pointInWebView.x, pointInWebView.y];
        [self.terminal.webView evaluateJavaScript:script completionHandler:^(id result, NSError *error) {
            if ([result isEqualToString:@"inside"]) {
                [self.terminal.webView evaluateJavaScript:@"exports.clearSelection()" completionHandler:nil];
            } else if ([result isEqualToString:@"start"] || [result isEqualToString:@"end"]) {
                [self.selectionHaptic prepare];
                [self.selectionHaptic impactOccurred];
                [self copySelectionToPasteboard];
            }
        }];
        return;
    }
    // No selection: a link under the finger opens; with mouse reporting on the
    // tap is a left click; else nothing.
    CGPoint pointInWebView = [gesture locationInView:self.terminal.webView];
    [self.terminal.webView evaluateJavaScript:[NSString stringWithFormat:@"exports.tapAt(%f,%f)", pointInWebView.x, pointInWebView.y]
                          completionHandler:nil];
}

#pragma mark - Selection edge auto-scroll

static CGFloat const AutoscrollEdgeInset = 56;
static CGFloat const AutoscrollMaxVelocity = 2400;

- (void)updateAutoscrollForPoint:(CGPoint)pointInSelf endpoint:(nullable NSString *)endpoint {
    self.autoscrollPoint = pointInSelf;
    self.autoscrollEndpoint = endpoint;
    CGRect visible = self.scrollbarView.frame;
    CGFloat topProximity = pointInSelf.y - CGRectGetMinY(visible);
    CGFloat bottomProximity = CGRectGetMaxY(visible) - pointInSelf.y;
    CGFloat velocity = 0;
    if (topProximity < AutoscrollEdgeInset && topProximity <= bottomProximity) {
        velocity = -AutoscrollMaxVelocity * (1 - MAX(0, topProximity) / AutoscrollEdgeInset);
    } else if (bottomProximity < AutoscrollEdgeInset) {
        velocity = AutoscrollMaxVelocity * (1 - MAX(0, bottomProximity) / AutoscrollEdgeInset);
    }
    self.autoscrollVelocity = velocity;
    if (velocity != 0 && self.autoscrollLink == nil) {
        self.autoscrollLink = [CADisplayLink displayLinkWithTarget:self selector:@selector(autoscrollTick:)];
        [self.autoscrollLink addToRunLoop:NSRunLoop.mainRunLoop forMode:NSRunLoopCommonModes];
    } else if (velocity == 0 && self.autoscrollLink != nil) {
        [self stopAutoscroll];
    }
}

- (void)stopAutoscroll {
    [self.autoscrollLink invalidate];
    self.autoscrollLink = nil;
    self.autoscrollVelocity = 0;
}

- (void)autoscrollTick:(CADisplayLink *)link {
    CGFloat distance = self.autoscrollVelocity * link.duration; // px this frame, signed: + toward newer output
    CGPoint webPoint = [self convertPoint:self.autoscrollPoint toView:self.terminal.webView];
    if (self.wheelMode) {
        // A guest program owns the screen (tmux, pi, less): there is no
        // scrollback of our own to pan, so the window is scrolled with wheel
        // events / cursor keys while the bridge keeps the selection's fixed
        // endpoint and captures the lines that leave the screen.
        NSString *direction = self.autoscrollVelocity > 0 ? @"down" : @"up";
        NSString *moving = self.autoscrollEndpoint ?: @"finger";
        NSString *scroll = [NSString stringWithFormat:@"exports.selectionEdgeScroll('%@',%f,%f,%f,'%@')", direction, fabs(distance), webPoint.x, webPoint.y, moving];
        [self.terminal.webView evaluateJavaScript:scroll completionHandler:nil];
    } else {
        UIScrollView *scrollView = self.scrollbarView;
        CGFloat offset = scrollView.contentOffset.y + distance;
        CGFloat maxOffset = scrollView.contentSize.height - scrollView.bounds.size.height;
        if (offset <= 0 || offset >= maxOffset)
            [self stopAutoscroll];
        offset = MAX(0, MIN(maxOffset, offset));
        // Drives scrollViewDidScroll → coalesced JS repaint; no update guard.
        [scrollView setContentOffset:CGPointMake(scrollView.contentOffset.x, offset) animated:NO];
    }
    // The viewport moved under the finger: keep extending the selection at the
    // same on-screen point (cell math is viewport-relative in the bridge).
    NSString *script;
    if (self.autoscrollEndpoint != nil)
        script = [NSString stringWithFormat:@"exports.moveSelectionEndpoint('%@',%f,%f)", self.autoscrollEndpoint, webPoint.x, webPoint.y];
    else
        script = [NSString stringWithFormat:@"exports.extendSelection(%f,%f)", webPoint.x, webPoint.y];
    [self.terminal.webView evaluateJavaScript:script completionHandler:nil];
    [self loupeTrackGesturePoint:webPoint];
}

#pragma mark - Pinch to zoom font

- (void)pinchedFontSize:(UIPinchGestureRecognizer *)gesture {
    if (gesture.state == UIGestureRecognizerStateBegan) {
        self.pinchBaseFontSize = UserPreferences.shared.fontSize.doubleValue;
    } else if (gesture.state == UIGestureRecognizerStateChanged) {
        CGFloat size = MAX(6, MIN(28, self.pinchBaseFontSize * gesture.scale));
        double rounded = round(size * 2) / 2;
        if (fabs(rounded - UserPreferences.shared.fontSize.doubleValue) >= 0.5)
            UserPreferences.shared.fontSize = @(rounded);
    }
}

#pragma mark - Output pill and copy toast

- (void)showOutputPill {
    if (self.outputPill == nil) {
        UILabel *pill = [UILabel new];
        pill.text = @"  ↓  new output  ";
        pill.font = [UIFont systemFontOfSize:13 weight:UIFontWeightSemibold];
        pill.textColor = UIColor.whiteColor;
        pill.backgroundColor = [UIColor colorWithWhite:0.1 alpha:0.75];
        pill.layer.cornerRadius = 14;
        pill.layer.masksToBounds = YES;
        pill.textAlignment = NSTextAlignmentCenter;
        pill.userInteractionEnabled = YES;
        [pill addGestureRecognizer:[[UITapGestureRecognizer alloc] initWithTarget:self action:@selector(outputPillTapped:)]];
        self.outputPill = pill;
        [self addSubview:pill];
    }
    CGRect bounds = self.bounds;
    self.outputPill.frame = CGRectMake(0, 0, 132, 28);
    self.outputPill.center = CGPointMake(CGRectGetMidX(bounds), CGRectGetMaxY(bounds) - 44);
    self.outputPill.hidden = NO;
    [UIView animateWithDuration:0.15 animations:^{
        self.outputPill.alpha = 1;
    }];
}

- (void)hideOutputPill {
    [UIView animateWithDuration:0.2 animations:^{
        self.outputPill.alpha = 0;
    } completion:^(BOOL finished) {
        self.outputPill.hidden = YES;
    }];
}

- (void)outputPillTapped:(UITapGestureRecognizer *)gesture {
    [self hideOutputPill];
    [self.terminal.webView evaluateJavaScript:@"exports.scrollToBottom()" completionHandler:nil];
}

- (void)showCopyToastWithLength:(NSUInteger)length {
    if (self.clipboardToast == nil) {
        UILabel *toast = [UILabel new];
        toast.font = [UIFont systemFontOfSize:13 weight:UIFontWeightMedium];
        toast.textColor = UIColor.whiteColor;
        toast.backgroundColor = [UIColor colorWithWhite:0 alpha:0.7];
        toast.layer.cornerRadius = 10;
        toast.layer.masksToBounds = YES;
        toast.textAlignment = NSTextAlignmentCenter;
        toast.userInteractionEnabled = NO;
        self.clipboardToast = toast;
        [self addSubview:toast];
    }
    self.clipboardToast.text = [NSString stringWithFormat:@"  Copied %lu chars  ", (unsigned long)length];
    [self.clipboardToast sizeToFit];
    self.clipboardToast.center = CGPointMake(CGRectGetMidX(self.bounds), CGRectGetMaxY(self.bounds) - 60);
    // Cancel any in-flight fade so a rapid second copy stays visible.
    [self.toastAnimator stopAnimation:YES];
    self.toastAnimator = nil;
    self.clipboardToast.alpha = 1;
    self.clipboardToast.hidden = NO;
    self.toastAnimator = [[UIViewPropertyAnimator alloc] initWithDuration:0.9 curve:UIViewAnimationCurveEaseIn animations:^{
        self.clipboardToast.alpha = 0;
    }];
    [self.toastAnimator addCompletion:^(UIViewAnimatingPosition finalPosition) {
        self.clipboardToast.hidden = YES;
    }];
    [self.toastAnimator startAnimationAfterDelay:0.8];
}

- (void)hidePasteMenu {
    if (@available(iOS 16.0, *)) {
        [self.pasteEditMenu dismissMenu];
    } else {
        [UIMenuController.sharedMenuController setMenuVisible:NO animated:YES];
    }
}

- (BOOL)gestureRecognizer:(UIGestureRecognizer *)gestureRecognizer shouldRecognizeSimultaneouslyWithGestureRecognizer:(UIGestureRecognizer *)otherGestureRecognizer {
    return YES;
}

- (BOOL)gestureRecognizerShouldBegin:(UIGestureRecognizer *)gestureRecognizer {
    // The relative drag moves the armed endpoint from anywhere — except from
    // on a handle, where the handle's own direct drag is in charge.
    if (gestureRecognizer == self.selectionNudgePan)
        return ![self tapIsOnSelectionHandle:[gestureRecognizer locationInView:self]];
    return YES;
}

- (void)selectTerminalText:(UILongPressGestureRecognizer *)gesture {
    if (!self.terminal.loaded)
        return;
    CGPoint pointInSelf = [gesture locationInView:self];
    CGPoint pointInWebView = [gesture locationInView:self.terminal.webView];
    if (gesture.state == UIGestureRecognizerStateBegan) {
        // Hold still → paste popup. Move → selection drag. Decide by movement.
        self.selectionDragMode = NO;
        [self armEndpoint:nil];
        self.selectionGestureStart = pointInSelf;
        self.longPressHoldTimer = [NSTimer scheduledTimerWithTimeInterval:0.35
                                                                     target:self
                                                                   selector:@selector(showPasteMenuFromTimer:)
                                                                   userInfo:[NSValue valueWithCGPoint:pointInSelf]
                                                                    repeats:NO];
    } else if (gesture.state == UIGestureRecognizerStateChanged) {
        if (!self.selectionDragMode) {
            CGFloat moved = hypot(pointInSelf.x - self.selectionGestureStart.x, pointInSelf.y - self.selectionGestureStart.y);
            if (moved < 15)
                return; // still holding still; the paste timer keeps ticking
            [self.longPressHoldTimer invalidate];
            self.longPressHoldTimer = nil;
            self.selectionDragMode = YES;
            self.scrollbarView.scrollEnabled = NO;
            [self.terminal.webView evaluateJavaScript:[NSString stringWithFormat:@"exports.beginSelection(%f,%f)", pointInWebView.x, pointInWebView.y] completionHandler:nil];
        }
        [self loupeTrackGesturePoint:pointInWebView];
        [self updateAutoscrollForPoint:pointInSelf endpoint:nil];
        [self.terminal.webView evaluateJavaScript:[NSString stringWithFormat:@"exports.extendSelection(%f,%f)", pointInWebView.x, pointInWebView.y] completionHandler:nil];
    } else if (gesture.state == UIGestureRecognizerStateEnded) {
        [self.longPressHoldTimer invalidate];
        self.longPressHoldTimer = nil;
        [self hideSelectionLoupe];
        [self stopAutoscroll];
        if (self.selectionDragMode) {
            self.scrollbarView.scrollEnabled = !self.wheelMode && self.armedEndpoint == nil;
            // Auto-copy is the copy UX: every settled selection copies.
            [self copySelectionToPasteboard];
        }
        self.selectionDragMode = NO;
    } else {
        [self.longPressHoldTimer invalidate];
        self.longPressHoldTimer = nil;
        [self hideSelectionLoupe];
        [self stopAutoscroll];
        if (self.selectionDragMode)
            self.scrollbarView.scrollEnabled = !self.wheelMode && self.armedEndpoint == nil;
        self.selectionDragMode = NO;
    }
}

- (void)showPasteMenuFromTimer:(NSTimer *)timer {
    self.longPressHoldTimer = nil;
    self.selectionDragMode = NO;
    CGPoint point = ((NSValue *)timer.userInfo).CGPointValue;
    if (@available(iOS 16.0, *)) {
        if (self.pasteEditMenu == nil) {
            self.pasteEditMenu = [[UIEditMenuInteraction alloc] initWithDelegate:self];
            [self addInteraction:self.pasteEditMenu];
        }
        [self.pasteEditMenu presentEditMenuWithConfiguration:[UIEditMenuConfiguration configurationWithIdentifier:nil sourcePoint:point]];
    } else {
        UIMenuController *menuController = UIMenuController.sharedMenuController;
        UIMenuItem *pasteItem = [[UIMenuItem alloc] initWithTitle:@"Paste" action:@selector(paste:)];
        [menuController setMenuItems:@[pasteItem]];
        [menuController setTargetRect:CGRectMake(point.x, point.y, 1, 1) inView:self];
        [menuController setMenuVisible:YES animated:YES];
    }
}

- (UIMenu *)editMenuInteraction:(UIEditMenuInteraction *)interaction menuForConfiguration:(UIEditMenuConfiguration *)configuration suggestedActions:(NSArray<UIMenuElement *> *)suggestedActions API_AVAILABLE(ios(16.0)) {
    __weak TerminalView *view = self;
    UIAction *paste = [UIAction actionWithTitle:@"Paste" image:[UIImage systemImageNamed:@"doc.on.clipboard"] identifier:nil handler:^(UIAction *action) {
        [view paste:nil];
    }];
    return [UIMenu menuWithChildren:@[paste]];
}

// The edit menu interaction was removed: auto-copy on selection settle is
// the copy UX, and Select All was never useful on a terminal.


- (void)clearScrollback:(UIKeyCommand *)command {
    [self.terminal.webView evaluateJavaScript:@"exports.clearScrollback()" completionHandler:nil];
}

#pragma mark Floating cursor

- (void)updateFloatingCursorSensitivity {
    [self.terminal.webView evaluateJavaScript:@"exports.getCharacterSize()" completionHandler:^(NSArray *charSizeRaw, NSError *error) {
        if (error != nil) {
            NSLog(@"error getting character size: %@", error);
            return;
        }
        if (![charSizeRaw isKindOfClass:NSArray.class] || charSizeRaw.count < 2 ||
            ![charSizeRaw[0] isKindOfClass:NSNumber.class] || ![charSizeRaw[1] isKindOfClass:NSNumber.class])
            return;
        CGSize charSize = CGSizeMake([charSizeRaw[0] doubleValue], [charSizeRaw[1] doubleValue]);
        if (!isfinite(charSize.width) || !isfinite(charSize.height) || charSize.width <= 0 || charSize.height <= 0)
            return;
        double sensitivity = 0.5;
        self.floatingCursorSensitivity = CGSizeMake(charSize.width / sensitivity, charSize.height / sensitivity);
    }];
}

- (struct rowcol)rowcolFromPoint:(CGPoint)point {
    CGSize sensitivity = self.actualFloatingCursorSensitivity;
    return (struct rowcol) {
        .row = (int) (-point.y / sensitivity.height),
        .col = (int) (point.x / sensitivity.width),
    };
}

- (void)beginFloatingCursorAtPoint:(CGPoint)point {
    self.actualFloatingCursorSensitivity = self.floatingCursorSensitivity;
    self.floatingCursor = [self rowcolFromPoint:point];
}

- (void)updateFloatingCursorAtPoint:(CGPoint)point {
    // UIKit can probe the floating cursor before a terminal is attached; a nil
    // terminal here used to crash appendString: with a nil arrow sequence.
    if (self.terminal == nil || self.terminal.webView == nil)
        return;
    struct rowcol newPos = [self rowcolFromPoint:point];
    int rowDiff = newPos.row - self.floatingCursor.row;
    int colDiff = newPos.col - self.floatingCursor.col;
    NSMutableString *arrows = [NSMutableString string];
    for (int i = 0; i < abs(rowDiff); i++) {
        [arrows appendString:[self.terminal arrow:rowDiff > 0 ? 'A': 'B'] ?: @""];
    }
    for (int i = 0; i < abs(colDiff); i++) {
        [arrows appendString:[self.terminal arrow:colDiff > 0 ? 'C': 'D'] ?: @""];
    }
    [self insertText:arrows];
    self.floatingCursor = newPos;
}

- (void)endFloatingCursor {
    self.floatingCursor = (struct rowcol) {};
}

#pragma mark Keyboard Traits

- (UITextSmartDashesType)smartDashesType API_AVAILABLE(ios(11)) {
    return UITextSmartDashesTypeNo;
}
- (UITextSmartQuotesType)smartQuotesType API_AVAILABLE(ios(11)) {
    return UITextSmartQuotesTypeNo;
}
- (UITextSmartInsertDeleteType)smartInsertDeleteType API_AVAILABLE(ios(11)) {
    return UITextSmartInsertDeleteTypeNo;
}
- (UITextAutocapitalizationType)autocapitalizationType {
    return UITextAutocapitalizationTypeNone;
}
- (UITextAutocorrectionType)autocorrectionType {
    return UITextAutocorrectionTypeNo;
}
// Apparently required on iOS 15+: https://stackoverflow.com/a/72359764
- (UITextSpellCheckingType)spellCheckingType {
    return UITextSpellCheckingTypeNo;
}

#pragma mark Hardware Keyboard

// UIKit's opaque key-input constants -> key names the frontend's encoder
// understands (NAMED_KEYS in xterm-term-bridge.js); single characters pass through.
static NSString *TerminalKeyName(NSString *input) {
    static NSDictionary<NSString *, NSString *> *names;
    static dispatch_once_t onceToken;
    dispatch_once(&onceToken, ^{
        names = @{
            UIKeyInputUpArrow: @"Up", UIKeyInputDownArrow: @"Down",
            UIKeyInputLeftArrow: @"Left", UIKeyInputRightArrow: @"Right",
            UIKeyInputEscape: @"Escape",
            UIKeyInputHome: @"Home", UIKeyInputEnd: @"End",
            UIKeyInputPageUp: @"PageUp", UIKeyInputPageDown: @"PageDown",
            UIKeyInputF1: @"F1", UIKeyInputF2: @"F2", UIKeyInputF3: @"F3", UIKeyInputF4: @"F4",
            UIKeyInputF5: @"F5", UIKeyInputF6: @"F6", UIKeyInputF7: @"F7", UIKeyInputF8: @"F8",
            UIKeyInputF9: @"F9", UIKeyInputF10: @"F10", UIKeyInputF11: @"F11", UIKeyInputF12: @"F12",
            @"\t": @"Tab", @"\r": @"Enter",
        };
    });
    return names[input] ?: input;
}

- (void)handleKeyCommand:(UIKeyCommand *)command {
    NSString *key = command.input;
    UIKeyModifierFlags flags = command.modifierFlags;
    TerminalKeyModifier mods = 0;
    if (flags & UIKeyModifierShift) mods |= TerminalKeyModifierShift;
    if (flags & UIKeyModifierAlternate) mods |= TerminalKeyModifierAlt;
    if (flags & UIKeyModifierControl) mods |= TerminalKeyModifierCtrl;
    if (flags & UIKeyModifierCommand) mods |= TerminalKeyModifierMeta;
    // Caps Lock mapping. UIKit reports the Caps Lock key itself as a command
    // only on pre-iOS-13 (see keyCommands); Escape sends Escape, Control adds
    // the Ctrl modifier to the key pressed with it.
    CapsLockMapping capsLock = UserPreferences.shared.capsLockMapping;
    if ((flags & UIKeyModifierAlphaShift) && capsLock != CapsLockMapNone) {
        if (key.length == 0) {
            if (capsLock == CapsLockMapEscape)
                [self sendKey:@"Escape" modifiers:0];
            return;
        }
        if (capsLock == CapsLockMapControl)
            mods |= TerminalKeyModifierCtrl;
    }
    if (key.length == 0)
        return;
    if ([key isEqualToString:@"`"] && UserPreferences.shared.backtickMapEscape && mods == 0)
        key = @"Escape";
    [self sendKey:TerminalKeyName(key) modifiers:mods];
}

- (void)sendKey:(NSString *)key modifiers:(TerminalKeyModifier)modifiers {
    if (modifiers & TerminalKeyModifierMeta)
        return; // Command is reserved for app shortcuts
    TerminalKeyModifier mods = modifiers;
    // Same Ctrl-bar rule as typed text: one-shot unless the bar key is held.
    if (self.controlKey.selected) {
        if (!self.controlKey.highlighted)
            self.controlKey.selected = NO;
        mods |= TerminalKeyModifierCtrl;
    }
    if (self.terminal.loaded && self.terminal.keyEncoder && self.terminal.webView != nil) {
        // The frontend encodes against the guest's live modes (application
        // cursor keys, modifyOtherKeys...): encodeKey in xterm-term-bridge.js.
        // Frontends without that capability (Ghostty) use the legacy path below.
        NSString *script = [NSString stringWithFormat:@"exports.nativeKey(%@, %lu)", TerminalJSONString(key), (unsigned long)mods];
        [self.terminal.webView evaluateJavaScript:script completionHandler:nil];
        return;
    }
    [self sendKeyBeforeFrontendLoads:key modifiers:mods];
}

// Startup fallback: the pty is already running before the frontend has
// loaded (boot messages, early typing). Legacy encodings only, so keys
// still reach the guest; mode-aware encoding starts with the frontend.
- (void)sendKeyBeforeFrontendLoads:(NSString *)key modifiers:(TerminalKeyModifier)mods {
    BOOL ctrl = (mods & TerminalKeyModifierCtrl) != 0;
    BOOL alt = (mods & TerminalKeyModifierAlt) != 0;
    BOOL shift = (mods & TerminalKeyModifierShift) != 0;
    if (key.length == 1) {
        // Control wins over Shift and Alt (Ctrl+Shift+x is a control char,
        // not a capital letter); Alt prefixes the shifted character.
        if (ctrl) {
            if ([key isEqualToString:@"2"]) key = @"@";
            else if ([key isEqualToString:@"6"]) key = @"^";
            else if ([key isEqualToString:@"-"]) key = @"_";
            [self insertControlChar:[key characterAtIndex:0]];
        } else if (alt) {
            [self insertText:[@"\x1b" stringByAppendingString:shift ? key.uppercaseString : key]];
        } else {
            [self insertText:shift ? key.uppercaseString : key];
        }
        return;
    }
    if ([key isEqualToString:@"Escape"]) { [self insertText:@"\x1b"]; return; }
    if ([key isEqualToString:@"Tab"]) { [self insertText:shift ? @"\x1b[Z" : @"\t"]; return; }
    if ([key isEqualToString:@"Enter"]) { [self insertText:@"\r"]; return; }
    unichar direction = [key isEqualToString:@"Up"] ? 'A' : [key isEqualToString:@"Down"] ? 'B'
        : [key isEqualToString:@"Right"] ? 'C' : [key isEqualToString:@"Left"] ? 'D' : 0;
    if (direction) {
        if (mods == 0) {
            [self insertText:[self.terminal arrow:direction]];
        } else {
            unsigned long m = 1 + (shift ? 1 : 0) + (alt ? 2 : 0) + (ctrl ? 4 : 0);
            [self insertText:[NSString stringWithFormat:@"\x1b[1;%lu%c", m, direction]];
        }
        return;
    }
    static NSDictionary<NSString *, NSString *> *bare;
    static dispatch_once_t onceToken;
    dispatch_once(&onceToken, ^{
        bare = @{
            @"Home": @"\x1b[H", @"End": @"\x1b[F", @"PageUp": @"\x1b[5~", @"PageDown": @"\x1b[6~",
            @"F1": @"\x1bOP", @"F2": @"\x1bOQ", @"F3": @"\x1bOR", @"F4": @"\x1bOS",
            @"F5": @"\x1b[15~", @"F6": @"\x1b[17~", @"F7": @"\x1b[18~", @"F8": @"\x1b[19~",
            @"F9": @"\x1b[20~", @"F10": @"\x1b[21~", @"F11": @"\x1b[23~", @"F12": @"\x1b[24~",
        };
    });
    if (mods == 0 && bare[key] != nil)
        [self insertText:bare[key]];
    // Modified navigation/function keys need the frontend's encoder.
}

static const char *alphabet = "abcdefghijklmnopqrstuvwxyz";
static const char *controlKeys = "abcdefghijklmnopqrstuvwxyz@^26-=[]\\ ";
static const char *metaKeys = "abcdefghijklmnopqrstuvwxyz0123456789-=[]\\;',./";

- (NSArray<UIKeyCommand *> *)keyCommands {
    if (_keyCommands != nil)
        return _keyCommands;
    _keyCommands = [NSMutableArray new];
    [self addKeys:controlKeys withModifiers:UIKeyModifierControl];
    // Navigation keys, bare: Esc, arrows, Home/End/PgUp/PgDn, Tab.
    for (NSString *specialKey in @[UIKeyInputEscape, UIKeyInputUpArrow, UIKeyInputDownArrow, UIKeyInputLeftArrow, UIKeyInputRightArrow,
                                   UIKeyInputHome, UIKeyInputEnd, UIKeyInputPageUp, UIKeyInputPageDown, @"\t"]) {
        [self addKey:specialKey withModifiers:0];
    }
    // Modified navigation keys and F1–F12 (iOS 15 constants): Shift, Ctrl,
    // Option-as-Alt (only when the Option mapping says so) and their pairs —
    // the CSI 1;m / CSI n;m forms ble.sh, vim, tmux and less expect. Without
    // these UIKit drops the key entirely (no text for a modified arrow).
    NSMutableArray<NSNumber *> *modSets = [NSMutableArray arrayWithArray:@[
        @(UIKeyModifierShift), @(UIKeyModifierControl), @(UIKeyModifierShift | UIKeyModifierControl)]];
    if (UserPreferences.shared.optionMapping == OptionMapEsc) {
        [modSets addObjectsFromArray:@[@(UIKeyModifierAlternate), @(UIKeyModifierShift | UIKeyModifierAlternate),
                                       @(UIKeyModifierControl | UIKeyModifierAlternate),
                                       @(UIKeyModifierShift | UIKeyModifierControl | UIKeyModifierAlternate)]];
    }
    NSArray<NSString *> *cursorAndPageKeys = @[
        UIKeyInputUpArrow, UIKeyInputDownArrow, UIKeyInputLeftArrow, UIKeyInputRightArrow,
        UIKeyInputHome, UIKeyInputEnd, UIKeyInputPageUp, UIKeyInputPageDown];
    for (NSString *key in cursorAndPageKeys)
        for (NSNumber *set in modSets)
            [self addKey:key withModifiers:set.unsignedIntegerValue];
    NSArray<NSString *> *functionKeys = @[
        UIKeyInputF1, UIKeyInputF2, UIKeyInputF3, UIKeyInputF4, UIKeyInputF5, UIKeyInputF6,
        UIKeyInputF7, UIKeyInputF8, UIKeyInputF9, UIKeyInputF10, UIKeyInputF11, UIKeyInputF12];
    for (NSString *key in functionKeys) {
        [self addKey:key withModifiers:0];
        for (NSNumber *set in modSets)
            [self addKey:key withModifiers:set.unsignedIntegerValue];
    }
    [self addKey:@"\t" withModifiers:UIKeyModifierShift]; // backtab (CSI Z)
    for (NSNumber *set in modSets)
        [self addKey:@"\r" withModifiers:set.unsignedIntegerValue]; // modified Enter, encoded on request
    if (UserPreferences.shared.capsLockMapping != CapsLockMapNone) {
        if (@available(iOS 13, *)); else {
            [self addKeys:controlKeys withModifiers:UIKeyModifierAlphaShift];
            [self addKeys:alphabet withModifiers:0];
            [self addKeys:alphabet withModifiers:UIKeyModifierShift];
            [self addKey:@"" withModifiers:UIKeyModifierAlphaShift]; // otherwise tap of caps lock can switch layouts
        }
    }
    if (UserPreferences.shared.optionMapping == OptionMapEsc) {
        [self addKeys:metaKeys withModifiers:UIKeyModifierAlternate];
    }
    if (UserPreferences.shared.backtickMapEscape) {
        [self addKey:@"`" withModifiers:0];
    }
    [_keyCommands addObject:[UIKeyCommand keyCommandWithInput:@"k"
                                                modifierFlags:UIKeyModifierCommand|UIKeyModifierShift
                                                       action:@selector(clearScrollback:)
                                         discoverabilityTitle:@"Clear Scrollback"]];
    return _keyCommands;
}

- (void)addKeys:(const char *)keys withModifiers:(UIKeyModifierFlags)modifiers {
    for (size_t i = 0; keys[i] != '\0'; i++) {
        [self addKey:[NSString stringWithFormat:@"%c", keys[i]] withModifiers:modifiers];
    }
}

- (void)addKey:(NSString *)key withModifiers:(UIKeyModifierFlags)modifiers {
    UIKeyCommand *command = [UIKeyCommand keyCommandWithInput:key
                                                modifierFlags:modifiers
                                                       action:@selector(handleKeyCommand:)];
    if (@available(iOS 15, *)) {
        command.wantsPriorityOverSystemBehavior = YES;
    }
    [_keyCommands addObject:command];
}

- (void)keyCommandTriggered:(UIKeyCommand *)sender {
    dispatch_async(dispatch_get_main_queue(), ^{
        [self handleKeyCommand:sender];
    });
}

- (void)pressesBegan:(NSSet<UIPress *> *)presses withEvent:(UIPressesEvent *)event {
    if (@available(iOS 13.4, *)) {
        UIKey *key = presses.anyObject.key;
        if (UserPreferences.shared.overrideControlSpace &&
            key.keyCode == UIKeyboardHIDUsageKeyboardSpacebar &&
            key.modifierFlags & UIKeyModifierControl) {
            return [self insertControlChar:' '];
        }
    }
    return [super pressesBegan:presses withEvent:event];
}

#pragma mark UITextInput stubs

#if 0
#define LogStub() NSLog(@"%s", __func__)
#else
#define LogStub()
#endif

- (NSWritingDirection)baseWritingDirectionForPosition:(nonnull UITextPosition *)position inDirection:(UITextStorageDirection)direction { LogStub(); return NSWritingDirectionLeftToRight; }
- (void)setBaseWritingDirection:(NSWritingDirection)writingDirection forRange:(nonnull UITextRange *)range { LogStub(); }
- (UITextPosition *)beginningOfDocument { LogStub(); return nil; }
- (CGRect)caretRectForPosition:(nonnull UITextPosition *)position { LogStub(); return CGRectZero; }
- (nullable UITextRange *)characterRangeAtPoint:(CGPoint)point { LogStub(); return nil; }
- (nullable UITextRange *)characterRangeByExtendingPosition:(nonnull UITextPosition *)position inDirection:(UITextLayoutDirection)direction { LogStub(); return nil; }
- (nullable UITextPosition *)closestPositionToPoint:(CGPoint)point { LogStub(); return nil; }
- (nullable UITextPosition *)closestPositionToPoint:(CGPoint)point withinRange:(nonnull UITextRange *)range { LogStub(); return nil; }
- (NSComparisonResult)comparePosition:(nonnull UITextPosition *)position toPosition:(nonnull UITextPosition *)other { LogStub(); return NSOrderedSame; }
- (UITextPosition *)endOfDocument { LogStub(); return nil; }
- (CGRect)firstRectForRange:(nonnull UITextRange *)range { LogStub(); return CGRectZero; }
- (NSDictionary<NSAttributedStringKey,id> *)markedTextStyle { LogStub(); return nil; }
- (void)setMarkedTextStyle:(NSDictionary<NSAttributedStringKey,id> *)markedTextStyle { LogStub(); }
- (NSInteger)offsetFromPosition:(nonnull UITextPosition *)from toPosition:(nonnull UITextPosition *)toPosition { LogStub(); return 0; }
- (nullable UITextPosition *)positionFromPosition:(nonnull UITextPosition *)position inDirection:(UITextLayoutDirection)direction offset:(NSInteger)offset { LogStub(); return nil; }
- (nullable UITextPosition *)positionFromPosition:(nonnull UITextPosition *)position offset:(NSInteger)offset { LogStub(); return nil; }
- (nullable UITextPosition *)positionWithinRange:(nonnull UITextRange *)range farthestInDirection:(UITextLayoutDirection)direction { LogStub(); return nil; }
- (void)replaceRange:(nonnull UITextRange *)range withText:(nonnull NSString *)text { LogStub(); }
- (void)setSelectedTextRange:(UITextRange *)selectedTextRange { LogStub(); }
- (nonnull NSArray<UITextSelectionRect *> *)selectionRectsForRange:(nonnull UITextRange *)range { LogStub(); return @[]; }
- (nullable UITextRange *)textRangeFromPosition:(nonnull UITextPosition *)fromPosition toPosition:(nonnull UITextPosition *)toPosition { LogStub(); return nil; }

// conforming to UITextInput makes this view default to being an accessibility element, which blocks selecting anything in it
- (BOOL)isAccessibilityElement { return NO; }

@end
