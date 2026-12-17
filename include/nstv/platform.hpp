#pragma once

#include <string>
#include <ctime>

namespace nstv {


struct PlatformLocalTime {
  int year = 1970;
  int month = 1;
  int day = 1;
  int hour = 0;
  int minute = 0;
  int second = 0;
  int utcOffsetSeconds = 0;
  std::string timezoneName;
};

enum class Button {
  None,
  Up,
  Down,
  Left,
  Right,
  Select,
  Back,
  Menu,
  Favorite,
  FavoriteToggle,
  ShoulderLeft,
  ShoulderRight,
  Quit
};

// Which part of the controller is connected. LeftOnly / RightOnly: a single Joy-Con.
enum class ControllerSide {
  Both,
  LeftOnly,
  RightOnly
};

enum class InputType {
  None,
  Button,
  TouchDown,
  TouchMove,
  TouchUp
};

struct InputEvent {
  InputType type = InputType::None;
  Button button = Button::None;
  int x = 0;
  int y = 0;
  int fingerId = -1;
};

void platformInit();
void platformExit();
Button pollButton();
Button pollButtonBlocking();
InputEvent pollInput();
// As of the last pollInput(). Always Both outside the Switch.
ControllerSide controllerSide();
void clearScreen();
void presentScreen();
void sleepMs(int ms);
std::time_t currentUnixTime();
bool localTimeFromUnix(std::time_t timestamp, PlatformLocalTime &out);
bool unixTimeFromLocal(int year, int month, int day, int hour, int minute, int second, std::time_t &out);
void setMediaPlaybackActive(bool active);
bool platformIsDockedMode();
// Console UI language as a BCP-47-ish code ("pt-BR", "en-US", "es-ES"); empty if unknown.
std::string platformSystemLanguage();
std::string requestTextInput(const std::string &title, const std::string &initialValue = "", int maxLength = 512);

} // namespace nstv
