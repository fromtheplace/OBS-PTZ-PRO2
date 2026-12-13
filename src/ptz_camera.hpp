#pragma once
// Abstract PTZ camera interface. The Windows implementation lives in
// ptz_camera_dshow.cpp and drives UVC pan/tilt/zoom through DirectShow's
// IAMCameraControl, which is what the Logitech PTZ Pro 2 (V-U0035) exposes.

#include <memory>
#include <string>
#include <vector>

struct CameraInfo {
	std::string name; // friendly name, e.g. "Logitech PTZ Pro 2"
	std::string path; // device path, unique per USB port
};

struct AxisRange {
	long min = 0;
	long max = 0;
	long step = 1;
	long def = 0;
	bool valid = false;
};

struct CameraState {
	bool connected = false;
	long pan = 0;
	long tilt = 0;
	long zoom = 0;
	AxisRange panRange;
	AxisRange tiltRange;
	AxisRange zoomRange;
	bool autofocus = true;
	bool autofocusSupported = false;
	std::string error;
};

class PtzCamera {
public:
	virtual ~PtzCamera() = default;

	static std::vector<CameraInfo> enumerate();
	static std::unique_ptr<PtzCamera> create();

	virtual bool open(const std::string &devicePath, std::string &err) = 0;
	virtual void close() = 0;
	virtual bool isOpen() const = 0;

	// Velocities are -1..1. +pan = right, +tilt = up, +zoom = in.
	virtual void setVelocity(float pan, float tilt, float zoom) = 0;
	// scale 0..1 is the overall speed; slowWhenZoomed reduces pan/tilt speed at long zoom.
	virtual void setSpeed(float scale, bool slowWhenZoomed) = 0;
	virtual void invert(bool pan, bool tilt) = 0;

	virtual void moveTo(long pan, long tilt, long zoom) = 0;
	virtual void home() = 0;
	virtual void setAutofocus(bool on) = 0;

	virtual CameraState state() const = 0;
};
