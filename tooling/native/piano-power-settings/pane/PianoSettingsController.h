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
@property(nonatomic, readonly) NSArray<NSArray<NSButton *> *> *radios;   // [group][option]
@property(nonatomic, readonly) NSTextField *statusField;
@property(nonatomic, readonly) NSButton *lockScreenButton;
- (NSView *)buildView;
- (void)refresh;                                               // "get", then the radios
- (void)applyResult:(const struct ps_client_result *)result;
@end
