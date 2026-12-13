#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <mmsystem.h>

#include <algorithm>

#include "joystick.hpp"

namespace joystick {

const char *const kAxisNames[6] = {"X", "Y", "Z", "R (twist)", "U", "V"};

static std::string toUtf8(const wchar_t *w)
{
	int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
	if (n <= 1)
		return {};
	std::string s(static_cast<size_t>(n - 1), '\0');
	WideCharToMultiByte(CP_UTF8, 0, w, -1, s.data(), n, nullptr, nullptr);
	return s;
}

std::vector<JoyDevice> enumerate()
{
	std::vector<JoyDevice> out;
	UINT n = joyGetNumDevs();
	for (UINT i = 0; i < n; ++i) {
		JOYCAPSW caps = {};
		if (joyGetDevCapsW(i, &caps, sizeof(caps)) != JOYERR_NOERROR)
			continue;
		JOYINFOEX info = {};
		info.dwSize = sizeof(info);
		info.dwFlags = JOY_RETURNALL;
		if (joyGetPosEx(i, &info) != JOYERR_NOERROR) // JOYERR_UNPLUGGED etc.
			continue;
		JoyDevice d;
		d.id = static_cast<int>(i);
		d.name = toUtf8(caps.szPname);
		if (d.name.empty())
			d.name = "Joystick";
		d.numButtons = static_cast<int>(caps.wNumButtons);
		out.push_back(d);
	}
	return out;
}

bool Reader::open(int id)
{
	JOYCAPSW caps = {};
	if (id < 0 || joyGetDevCapsW(static_cast<UINT>(id), &caps, sizeof(caps)) != JOYERR_NOERROR)
		return false;
	id_ = id;
	has_[0] = has_[1] = true;
	has_[2] = (caps.wCaps & JOYCAPS_HASZ) != 0;
	has_[3] = (caps.wCaps & JOYCAPS_HASR) != 0;
	has_[4] = (caps.wCaps & JOYCAPS_HASU) != 0;
	has_[5] = (caps.wCaps & JOYCAPS_HASV) != 0;
	lo_[0] = caps.wXmin;
	hi_[0] = caps.wXmax;
	lo_[1] = caps.wYmin;
	hi_[1] = caps.wYmax;
	lo_[2] = caps.wZmin;
	hi_[2] = caps.wZmax;
	lo_[3] = caps.wRmin;
	hi_[3] = caps.wRmax;
	lo_[4] = caps.wUmin;
	hi_[4] = caps.wUmax;
	lo_[5] = caps.wVmin;
	hi_[5] = caps.wVmax;
	return true;
}

JoyState Reader::read() const
{
	JoyState s;
	if (id_ < 0)
		return s;
	JOYINFOEX info = {};
	info.dwSize = sizeof(info);
	info.dwFlags = JOY_RETURNALL;
	if (joyGetPosEx(static_cast<UINT>(id_), &info) != JOYERR_NOERROR)
		return s;
	s.ok = true;
	const DWORD raw[6] = {info.dwXpos, info.dwYpos, info.dwZpos, info.dwRpos, info.dwUpos, info.dwVpos};
	for (int i = 0; i < 6; ++i) {
		s.hasAxis[i] = has_[i];
		if (!has_[i])
			continue;
		double span = double(hi_[i]) - double(lo_[i]);
		if (span <= 0)
			continue;
		double n = (double(raw[i]) - double(lo_[i])) / span * 2.0 - 1.0;
		s.axis[i] = static_cast<float>(std::clamp(n, -1.0, 1.0));
	}
	s.buttons = info.dwButtons;
	if (info.dwPOV != JOY_POVCENTERED && info.dwPOV <= 35900)
		s.povDegrees = static_cast<int>(info.dwPOV / 100);
	return s;
}

} // namespace joystick
