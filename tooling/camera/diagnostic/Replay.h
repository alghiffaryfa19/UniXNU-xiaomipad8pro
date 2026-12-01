// SPDX-License-Identifier: GPL-2.0-or-later
#import "FrameEvidence.h"
#import <Metal/Metal.h>

@interface Replay : NSObject
- (instancetype)initWithDevice:(id<MTLDevice>)device pluginPath:(NSString *)pluginPath;
- (BOOL)runSample:(CMSampleBufferRef)sample evidence:(FrameEvidence *)evidence
          prefix:(NSString *)prefix pattern:(BOOL)pattern;
@end
