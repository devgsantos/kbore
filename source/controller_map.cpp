#include "nstv/controller_map.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>

#include "nstv/i18n.hpp"

namespace nstv {
namespace {

// A stick counts as a direction past half tilt, and stops counting a bit closer to the center,
// so a hand that trembles around the limit does not produce several presses.
constexpr int kStickPress = 16384;
constexpr int kStickRelease = 10000;

// Hold-to-repeat, like a TV remote.
constexpr std::uint64_t kRepeatDelayMs = 350;
constexpr std::uint64_t kRepeatIntervalMs = 90;

constexpr std::uint32_t actionBit(Button button) {
  return 1u << static_cast<unsigned>(button);
}

// One direction at a time (never diagonal). `current` is kept until the stick clearly points
// elsewhere, so pushing right and drifting a little up keeps going right.
Button stickDirection(const StickPosition &stick, Button current) {
  int along = 0;
  int across = std::abs(stick.x);
  switch (current) {
    case Button::Up: along = stick.y; break;
    case Button::Down: along = -stick.y; break;
    case Button::Left: along = -stick.x; across = std::abs(stick.y); break;
    case Button::Right: along = stick.x; across = std::abs(stick.y); break;
    default: break;
  }
  if (along > kStickRelease && across * 2 < along * 3) return current;

  if (std::max(std::abs(stick.x), std::abs(stick.y)) < kStickPress) return Button::None;
  if (std::abs(stick.x) >= std::abs(stick.y)) return stick.x > 0 ? Button::Right : Button::Left;
  return stick.y > 0 ? Button::Up : Button::Down;
}

struct Binding {
  std::uint32_t pad;
  Button button;
};

constexpr Binding kCommonBindings[] = {
  {PadBit::L, Button::ShoulderLeft},
  {PadBit::R, Button::ShoulderRight},
};

constexpr Binding kNormalBindings[] = {
  {PadBit::Up, Button::Up}, {PadBit::Down, Button::Down}, {PadBit::Left, Button::Left}, {PadBit::Right, Button::Right},
  {PadBit::A, Button::Select}, {PadBit::B, Button::Back}, {PadBit::X, Button::Favorite}, {PadBit::Y, Button::FavoriteToggle},
  {PadBit::Plus, Button::Menu}, {PadBit::Minus, Button::Quit},
};

constexpr Binding kLeftOnlyBindings[] = {
  {PadBit::Left, Button::Select}, {PadBit::Down, Button::Back}, {PadBit::Up, Button::Favorite}, {PadBit::Right, Button::FavoriteToggle},
  {PadBit::Minus, Button::Menu}, {PadBit::ZL, Button::ShoulderRight},
};

// The order decides which one goes first when two are pressed in the same frame.
constexpr Button kOrder[] = {
  Button::Up, Button::Down, Button::Left, Button::Right, Button::Select, Button::Back,
  Button::ShoulderLeft, Button::ShoulderRight, Button::Favorite, Button::FavoriteToggle,
  Button::Menu, Button::Quit,
};

bool isDirection(Button button) {
  return button == Button::Up || button == Button::Down || button == Button::Left || button == Button::Right;
}

template <std::size_t N>
std::uint32_t applyBindings(const Binding (&bindings)[N], std::uint32_t held) {
  std::uint32_t actions = 0;
  for (const Binding &binding : bindings) {
    if (held & binding.pad) actions |= actionBit(binding.button);
  }
  return actions;
}

bool isWordChar(char c) {
  const unsigned char u = static_cast<unsigned char>(c);
  return std::isalnum(u) || u >= 0x80;  // >= 0x80: part of an accented letter
}

} // namespace

Button ControllerMapper::update(const PadSnapshot &pad, std::uint64_t nowMs) {
  leftStickDirection_ = stickDirection(pad.leftStick, leftStickDirection_);
  rightStickDirection_ = stickDirection(pad.rightStick, rightStickDirection_);

  std::uint32_t held = applyBindings(kCommonBindings, pad.held);
  if (pad.side == ControllerSide::LeftOnly) {
    held |= applyBindings(kLeftOnlyBindings, pad.held);
  } else {
    held |= applyBindings(kNormalBindings, pad.held);
    if (pad.side == ControllerSide::RightOnly && (pad.held & PadBit::ZR)) held |= actionBit(Button::ShoulderLeft);
  }
  if (leftStickDirection_ != Button::None) held |= actionBit(leftStickDirection_);
  if (rightStickDirection_ != Button::None) held |= actionBit(rightStickDirection_);

  // When a Joy-Con comes or goes the same button changes meaning: whatever is held at that
  // moment is ignored until released. Also covers the A that launched the app.
  if (!started_ || pad.side != side_) {
    started_ = true;
    side_ = pad.side;
    reported_ = held;
    repeat_ = Button::None;
    return Button::None;
  }

  reported_ &= held;
  for (Button button : kOrder) {
    const std::uint32_t bit = actionBit(button);
    if (!(held & bit) || (reported_ & bit)) continue;
    reported_ |= bit;
    if (isDirection(button)) {
      repeat_ = button;
      repeatNextMs_ = nowMs + kRepeatDelayMs;
    }
    return button;
  }

  if (repeat_ != Button::None) {
    if (!(held & actionBit(repeat_))) {
      repeat_ = Button::None;
    } else if (nowMs >= repeatNextMs_) {
      repeatNextMs_ = nowMs + kRepeatIntervalMs;
      return repeat_;
    }
  }
  return Button::None;
}

std::string controlText(const std::string &text, char button) {
  if (controllerSide() != ControllerSide::LeftOnly) return text;
  std::string name;
  switch (button) {
    case 'A': name = tr("left arrow"); break;
    case 'B': name = tr("down arrow"); break;
    case 'X': name = tr("up arrow"); break;
    case 'Y': name = tr("right arrow"); break;
    case '+': name = "-"; break;
    default: return text;
  }
  for (std::size_t i = 0; i < text.size(); ++i) {
    if (text[i] != button) continue;
    if (i > 0 && isWordChar(text[i - 1])) continue;
    if (i + 1 < text.size() && isWordChar(text[i + 1])) continue;
    // Capital letter at the start of a phrase: "Y resets", "...lower. Y resets", "...  |  B: cancel".
    const std::size_t before = i == 0 ? std::string::npos : text.find_last_not_of(' ', i - 1);
    const bool startsPhrase = before == std::string::npos || text[before] == '.' || text[before] == '|' || i - before > 2;
    if (startsPhrase) name[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(name[0])));
    return text.substr(0, i) + name + text.substr(i + 1);
  }
  return text;
}

std::string skipControlText(const std::string &text) {
  const ControllerSide side = controllerSide();
  const std::size_t at = text.find("L/R");
  if (side == ControllerSide::Both || at == std::string::npos) return text;
  return text.substr(0, at) + (side == ControllerSide::LeftOnly ? "L/ZL" : "ZR/R") + text.substr(at + 3);
}

} // namespace nstv
