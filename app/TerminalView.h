//
//  TerminalView.h
//  iSH
//
//  Created by Theodore Dubois on 11/3/17.
//

#import <UIKit/UIKit.h>
#import "Terminal.h"

enum OverrideAppearance {
    OverrideAppearanceNone,
    OverrideAppearanceLight,
    OverrideAppearanceDark,
};

// Key modifiers as the terminal frontend's key encoder expects them
// (xterm-term-bridge.js nativeKey: 1 shift, 2 alt, 4 ctrl, 8 meta).
typedef NS_OPTIONS(NSUInteger, TerminalKeyModifier) {
    TerminalKeyModifierShift = 1 << 0,
    TerminalKeyModifierAlt    = 1 << 1,
    TerminalKeyModifierCtrl   = 1 << 2,
    TerminalKeyModifierMeta   = 1 << 3,
};

@interface TerminalView : UIView <UITextInput, WKScriptMessageHandler, UIScrollViewDelegate>

@property IBInspectable (nonatomic) BOOL canBecomeFirstResponder;

@property (nonatomic) CGFloat overrideFontSize;
@property (readonly) CGFloat effectiveFontSize;
@property (nonatomic) enum OverrideAppearance overrideAppearance;

@property (nonatomic) UIKeyboardAppearance keyboardAppearance;

@property (weak) IBOutlet UIInputView *inputAccessoryView;
@property (weak) IBOutlet UIButton *controlKey;

@property (nonatomic) Terminal *terminal;

// Sends one named key ("F5", "Home", "Up", a single character...) through the
// terminal frontend's key encoder, which honors the guest's current modes.
// The Ctrl bar applies like it does to typed text (one-shot unless held).
- (void)sendKey:(NSString *)key modifiers:(TerminalKeyModifier)modifiers;

@end
