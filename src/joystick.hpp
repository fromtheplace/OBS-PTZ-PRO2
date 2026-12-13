#pragma once
// Minimal WinMM joystick reader. Handles generic USB joysticks with up to
// 6 axes (X Y Z R U V), 32 buttons and one POV hat.

#include <cstdint>
#include <string>
#include <vector>

struct JoyDevice {
	int id = -1;
	std::string name;
	int numButtons = 0;
};

struct JoyState {
	bool ok = false;
	bool hasAxis[6] = {true, true, false, false, false, false};
	float axis[6] = {0, 0, 0, 0, 0, 0}; // normalised -1..1
	uint32_t buttons = 0;
	int povDegrees = -1; // -1 when centred, otherwise 0..359 (0 = up)
};

namespace joystick {
extern const char *const kAxisNames[6];
std::vector<JoyDevice> enumerate();

class Reader {
public:
	bool open(int id);
	void close() { id_ = -1; }
	bool isOpen() const { return id_ >= 0; }
	int id() const { return id_; }
	JoyState read() const;

private:
	int id_ = -1;
	bool has_[6] = {true, true, false, false, false, false};
	unsigned lo_[6] = {0, 0, 0, 0, 0, 0};
	unsigned hi_[6] = {65535, 65535, 65535, 65535, 65535, 65535};
};
} // namespace joystick
