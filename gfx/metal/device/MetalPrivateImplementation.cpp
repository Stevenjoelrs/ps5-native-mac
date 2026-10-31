// The one translation unit that instantiates metal-cpp's selector and class tables (metal-cpp README:
// define *_PRIVATE_IMPLEMENTATION in exactly one .cpp before including the headers).
// SPDX-License-Identifier: GPL-2.0-only
#define NS_PRIVATE_IMPLEMENTATION
#define MTL_PRIVATE_IMPLEMENTATION
#define CA_PRIVATE_IMPLEMENTATION
#include <Foundation/Foundation.hpp>
#include <Metal/Metal.hpp>
#include <QuartzCore/QuartzCore.hpp>
