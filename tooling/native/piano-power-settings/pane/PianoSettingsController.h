// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// The view of the "Cover & Power Button" settings, shared by the preference pane (PianoTabletPane.m) and the fallback app
// (PianoTabletApp.m) so that both are the same code. Every change is a "set" request to piano-power-settings; nothing here writes
// the plist or a sysctl.
#import <Cocoa/Cocoa.h>
#include "PaneModel.h"

typedef int (^PianoSettingsTransport)(NSString *op, NSString *key, NSString *value, struct ps_client_result *result);

@interface PianoSettingsController : NSObject
@property(nonatomic, copy) PianoSettingsTransport transport;   // default: the Mach service
@property(nonatomic) BOOL synchronous;                         // tests: no background queue
@property(nonatomic) BOOL autoConfirm;                         // tests: skip the modal confirmation so nothing blocks on a run loop
@property(nonatomic, readonly) NSArray<NSArray<NSButton *> *> *radios;   // [group][option]
@property(nonatomic, readonly) NSArray<NSButton *> *restartButtons;      // the "重启到 / Restart into" choices (once, default)
@property(nonatomic, readonly) NSTextField *statusField;
@property(nonatomic, readonly) NSTextField *bootStatusField;             // the boot-flag line under "Restart into"
@property(nonatomic, readonly) NSButton *lockScreenButton;
- (NSView *)buildView;
- (void)refresh;                                               // "get", then the radios and the boot flag
- (void)applyResult:(const struct ps_client_result *)result;
// The restart itself is the client's job: after the daemon's write succeeds the pane runs /sbin/shutdown -r now (no sudo, no sysctl).
// Host tests inject a stand-in (PianoSettingsRestartRunner) so nothing restarts a real machine.
@property(nonatomic, copy) int (^restartRunner)(void);   // returns the restart command's exit status; default: /sbin/shutdown -r now
@end
