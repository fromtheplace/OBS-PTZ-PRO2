#pragma once
#include <string>

enum Action {
	ActHome = 0,
	ActZoomIn,
	ActZoomOut,
	ActAutofocus,
	ActSaveModifier, // hold while pressing a preset button to store instead of recall
	ActPreset1,
	ActPreset2,
	ActPreset3,
	ActPreset4,
	ActPreset5,
	ActPreset6,
	ActPreset7,
	ActPreset8,
	ActFocusNear, // appended at the end so saved button maps from earlier versions stay valid
	ActFocusFar,
	ActCount
};

constexpr int kPresetCount = 8;
extern const char *const kActionNames[ActCount];

struct Preset {
	bool valid = false;
	long pan = 0;
	long tilt = 0;
	long zoom = 0;
};

struct Config {
	std::string cameraPath;
	std::string cameraName;
	std::string joyName;
	int joyIndex = -1; // WinMM id at the time of saving; name is matched first
	int panAxis = 0;   // X
	int tiltAxis = 1;  // Y
	int zoomAxis = 2;  // Z (change to R for twist-zoom sticks)
	bool invPanAxis = false;
	bool invTiltAxis = true; // pushing forward = tilt up
	bool invZoomAxis = true; // pushing forward / throttle up = zoom in
	bool invertCamPan = false;
	bool invertCamTilt = false;
	int deadzone = 12; // percent
	bool fineCurve = true;
	bool slowWhenZoomed = true;
	int ptMode = 0; // 0 auto, 1 relative, 2 absolute (see PtMode)
	int speed = 50; // percent
	int buttons[ActCount];
	Preset presets[kPresetCount];

	Config();
	void load();
	void save() const;
};
