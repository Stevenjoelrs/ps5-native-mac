// Canonical PS5 libSceImeDialog guest ABI layouts.
#pragma once

#include <cstddef>
#include <cstdint>
#include <type_traits>

namespace ImeDialog {

struct Color {
    std::uint8_t r;
    std::uint8_t g;
    std::uint8_t b;
    std::uint8_t a;
};

struct ExtendedParam {
    std::uint32_t option;
    Color colorBase;
    Color colorLine;
    Color colorTextField;
    Color colorPreedit;
    Color colorButtonDefault;
    Color colorButtonFunction;
    Color colorButtonSymbol;
    Color colorText;
    Color colorSpecial;
    std::uint32_t priority;
    const char* additionalDictionaryPath;
    void* extKeyboardFilter;
    std::uint32_t disableDevice;
    std::uint32_t extKeyboardMode;
    std::int8_t reserved[60];
};

struct Param {
    std::int32_t userId;
    std::uint32_t type;
    std::uint64_t supportedLanguages;
    std::uint32_t enterLabel;
    std::uint32_t inputMethod;
    void* filter;
    std::uint32_t option;
    std::uint32_t maxTextLength;
    char16_t* inputTextBuffer;
    float posx;
    float posy;
    std::uint32_t horizontalAlignment;
    std::uint32_t verticalAlignment;
    const char16_t* placeholder;
    const char16_t* title;
    std::int8_t reserved[16];
};

struct Result {
    std::uint32_t endStatus;
    std::int8_t reserved[12];
};

struct PositionAndForm {
    std::uint32_t type;
    float posx;
    float posy;
    std::uint32_t horizontalAlignment;
    std::uint32_t verticalAlignment;
    std::uint32_t width;
    std::uint32_t height;
};

static_assert(std::is_standard_layout_v<Color>);
static_assert(alignof(Color) == 0x01);
static_assert(offsetof(Color, r) == 0x00);
static_assert(offsetof(Color, g) == 0x01);
static_assert(offsetof(Color, b) == 0x02);
static_assert(offsetof(Color, a) == 0x03);
static_assert(sizeof(Color) == 0x04);

static_assert(std::is_standard_layout_v<ExtendedParam>);
static_assert(alignof(ExtendedParam) == 0x08);
static_assert(offsetof(ExtendedParam, option) == 0x00);
static_assert(offsetof(ExtendedParam, colorBase) == 0x04);
static_assert(offsetof(ExtendedParam, colorLine) == 0x08);
static_assert(offsetof(ExtendedParam, colorTextField) == 0x0C);
static_assert(offsetof(ExtendedParam, colorPreedit) == 0x10);
static_assert(offsetof(ExtendedParam, colorButtonDefault) == 0x14);
static_assert(offsetof(ExtendedParam, colorButtonFunction) == 0x18);
static_assert(offsetof(ExtendedParam, colorButtonSymbol) == 0x1C);
static_assert(offsetof(ExtendedParam, colorText) == 0x20);
static_assert(offsetof(ExtendedParam, colorSpecial) == 0x24);
static_assert(offsetof(ExtendedParam, priority) == 0x28);
static_assert(offsetof(ExtendedParam, additionalDictionaryPath) == 0x30);
static_assert(offsetof(ExtendedParam, extKeyboardFilter) == 0x38);
static_assert(offsetof(ExtendedParam, disableDevice) == 0x40);
static_assert(offsetof(ExtendedParam, extKeyboardMode) == 0x44);
static_assert(offsetof(ExtendedParam, reserved) == 0x48);
static_assert(sizeof(ExtendedParam) == 0x88);

static_assert(std::is_standard_layout_v<Param>);
static_assert(alignof(Param) == 0x08);
static_assert(offsetof(Param, userId) == 0x00);
static_assert(offsetof(Param, type) == 0x04);
static_assert(offsetof(Param, supportedLanguages) == 0x08);
static_assert(offsetof(Param, enterLabel) == 0x10);
static_assert(offsetof(Param, inputMethod) == 0x14);
static_assert(offsetof(Param, filter) == 0x18);
static_assert(offsetof(Param, option) == 0x20);
static_assert(offsetof(Param, maxTextLength) == 0x24);
static_assert(offsetof(Param, inputTextBuffer) == 0x28);
static_assert(offsetof(Param, posx) == 0x30);
static_assert(offsetof(Param, posy) == 0x34);
static_assert(offsetof(Param, horizontalAlignment) == 0x38);
static_assert(offsetof(Param, verticalAlignment) == 0x3C);
static_assert(offsetof(Param, placeholder) == 0x40);
static_assert(offsetof(Param, title) == 0x48);
static_assert(offsetof(Param, reserved) == 0x50);
static_assert(sizeof(Param) == 0x60);

static_assert(std::is_standard_layout_v<Result>);
static_assert(alignof(Result) == 0x04);
static_assert(offsetof(Result, endStatus) == 0x00);
static_assert(offsetof(Result, reserved) == 0x04);
static_assert(sizeof(Result) == 0x10);

static_assert(std::is_standard_layout_v<PositionAndForm>);
static_assert(alignof(PositionAndForm) == 0x04);
static_assert(offsetof(PositionAndForm, type) == 0x00);
static_assert(offsetof(PositionAndForm, posx) == 0x04);
static_assert(offsetof(PositionAndForm, posy) == 0x08);
static_assert(offsetof(PositionAndForm, horizontalAlignment) == 0x0C);
static_assert(offsetof(PositionAndForm, verticalAlignment) == 0x10);
static_assert(offsetof(PositionAndForm, width) == 0x14);
static_assert(offsetof(PositionAndForm, height) == 0x18);
static_assert(sizeof(PositionAndForm) == 0x1C);

}  // namespace ImeDialog
