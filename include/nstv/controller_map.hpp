#pragma once

#include <cstdint>
#include <string>

#include "nstv/platform.hpp"

// Turns the physical controller into the app's buttons. No libnx here: platform.cpp fills
// PadSnapshot, so the rules can be checked on a PC.
namespace nstv {

// Physical buttons, named by what is printed on the Joy-Cons held upright.
namespace PadBit {
enum : std::uint32_t {
  A = 1u << 0,
  B = 1u << 1,
  X = 1u << 2,
  Y = 1u << 3,
  L = 1u << 4,
  R = 1u << 5,
  ZL = 1u << 6,
  ZR = 1u << 7,
  Plus = 1u << 8,
  Minus = 1u << 9,
  Up = 1u << 10,
  Down = 1u << 11,
  Left = 1u << 12,
  Right = 1u << 13,
};
} // namespace PadBit

// Stick position; up and right are positive, full tilt is about 32767.
struct StickPosition {
  int x = 0;
  int y = 0;
};

struct PadSnapshot {
  ControllerSide side = ControllerSide::Both;
  std::uint32_t held = 0;  // PadBit mask
  StickPosition leftStick;
  StickPosition rightStick;
};

// Both / RightOnly: the printed buttons. LeftOnly: the arrows become the mirror image of ABXY
// (left = A, right = Y, up = X, down = B), minus becomes +, and the stick navigates.
class ControllerMapper {
public:
  // Call once per frame. Returns the button pressed (or repeated by holding a direction).
  Button update(const PadSnapshot &pad, std::uint64_t nowMs);

private:
  bool started_ = false;
  ControllerSide side_ = ControllerSide::Both;
  std::uint32_t reported_ = 0;  // Held actions already returned (bit = Button value)
  Button leftStickDirection_ = Button::None;
  Button rightStickDirection_ = Button::None;
  Button repeat_ = Button::None;
  std::uint64_t repeatNextMs_ = 0;
};

// Texts that name a button ("Press Y on a channel"): with only the left Joy-Con in use, the
// first standalone `button` (A, B, X, Y or +) becomes the name of the mirrored button.
std::string controlText(const std::string &text, char button);
// The same for the "L/R" pair that skips backward / forward.
std::string skipControlText(const std::string &text);

} // namespace nstv
