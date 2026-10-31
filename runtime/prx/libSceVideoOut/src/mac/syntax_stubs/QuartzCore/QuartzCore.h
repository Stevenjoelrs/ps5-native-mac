// SANDBOX-ONLY syntax stub (see ../README.md): CALayer / CAMetalLayer as in the macOS 26 SDK
// (QuartzCore/CALayer.h, CAMetalLayer.h), only the members CocoaDisplayHost.mm uses.
#pragma once
#include <Foundation/Foundation.h>

@interface CALayer : NSObject
+ (nonnull instancetype)layer;
@property CGRect frame;
@property CGFloat contentsScale;
@end

@interface CAMetalLayer : CALayer
@property CGSize drawableSize;
@end
