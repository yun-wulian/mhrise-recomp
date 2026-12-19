#pragma once
// The phone's motion sensors as the console's six-axis sensor. hid.cpp asks for a reading; the sensor thread starts on
// the first ask (if "gyro" is on in mhr.ini) and stops by itself when the game stops asking.

#include "nnsdk/motion_filter.h"

namespace nnsdk::motion {

// The latest reading in the Switch's frame; false when motion is off, or the phone has no gyroscope or accelerometer
// (hid.cpp then reports the controller at rest, as before).
bool read(Reading* out, int64_t* delta_time_ns);

}  // namespace nnsdk::motion
