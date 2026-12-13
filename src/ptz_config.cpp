#include "ptz_config.hpp"

#include <obs-module.h>
#include <util/platform.h>

#include <string>

const char *const kActionNames[ActCount] = {"Home",     "Zoom in",  "Zoom out", "Toggle autofocus", "Save modifier",
					    "Preset 1", "Preset 2", "Preset 3", "Preset 4",
					    "Preset 5", "Preset 6", "Preset 7", "Preset 8",
					    "Focus -",  "Focus +"};

Config::Config()
{
	for (int i = 0; i < ActCount; ++i)
		buttons[i] = -1;
	// Sensible starting layout for a typical stick: trigger = home, thumb buttons zoom.
	buttons[ActHome] = 0;
	buttons[ActZoomIn] = 2;
	buttons[ActZoomOut] = 3;
}

static std::string configFile()
{
	char *p = obs_module_config_path("settings.json");
	if (!p)
		return {};
	std::string path = p;
	bfree(p);
	size_t slash = path.find_last_of("/\\");
	if (slash != std::string::npos)
		os_mkdirs(path.substr(0, slash).c_str());
	return path;
}

void Config::load()
{
	std::string file = configFile();
	if (file.empty())
		return;
	obs_data_t *d = obs_data_create_from_json_file_safe(file.c_str(), "bak");
	if (!d)
		return;

	cameraPath = obs_data_get_string(d, "camera_path");
	cameraName = obs_data_get_string(d, "camera_name");
	joyName = obs_data_get_string(d, "joy_name");
	joyIndex = obs_data_has_user_value(d, "joy_index") ? (int)obs_data_get_int(d, "joy_index") : -1;
	auto geti = [&](const char *k, int def) {
		return obs_data_has_user_value(d, k) ? (int)obs_data_get_int(d, k) : def;
	};
	auto getb = [&](const char *k, bool def) {
		return obs_data_has_user_value(d, k) ? obs_data_get_bool(d, k) : def;
	};
	panAxis = geti("pan_axis", panAxis);
	tiltAxis = geti("tilt_axis", tiltAxis);
	zoomAxis = geti("zoom_axis", zoomAxis);
	invPanAxis = getb("inv_pan_axis", invPanAxis);
	invTiltAxis = getb("inv_tilt_axis", invTiltAxis);
	invZoomAxis = getb("inv_zoom_axis", invZoomAxis);
	invertCamPan = getb("invert_cam_pan", invertCamPan);
	invertCamTilt = getb("invert_cam_tilt", invertCamTilt);
	deadzone = geti("deadzone", deadzone);
	fineCurve = getb("fine_curve", fineCurve);
	slowWhenZoomed = getb("slow_when_zoomed", slowWhenZoomed);
	speed = geti("speed", speed);
	ptMode = geti("pt_mode", ptMode);

	if (obs_data_array_t *arr = obs_data_get_array(d, "buttons")) {
		size_t n = obs_data_array_count(arr);
		for (size_t i = 0; i < n && i < (size_t)ActCount; ++i) {
			obs_data_t *it = obs_data_array_item(arr, i);
			buttons[i] = (int)obs_data_get_int(it, "b");
			obs_data_release(it);
		}
		obs_data_array_release(arr);
	}
	if (obs_data_array_t *arr = obs_data_get_array(d, "presets")) {
		size_t n = obs_data_array_count(arr);
		for (size_t i = 0; i < n && i < (size_t)kPresetCount; ++i) {
			obs_data_t *it = obs_data_array_item(arr, i);
			presets[i].valid = obs_data_get_bool(it, "valid");
			presets[i].pan = (long)obs_data_get_int(it, "pan");
			presets[i].tilt = (long)obs_data_get_int(it, "tilt");
			presets[i].zoom = (long)obs_data_get_int(it, "zoom");
			obs_data_release(it);
		}
		obs_data_array_release(arr);
	}
	obs_data_release(d);
}

void Config::save() const
{
	std::string file = configFile();
	if (file.empty())
		return;
	obs_data_t *d = obs_data_create();
	obs_data_set_string(d, "camera_path", cameraPath.c_str());
	obs_data_set_string(d, "camera_name", cameraName.c_str());
	obs_data_set_string(d, "joy_name", joyName.c_str());
	obs_data_set_int(d, "joy_index", joyIndex);
	obs_data_set_int(d, "pan_axis", panAxis);
	obs_data_set_int(d, "tilt_axis", tiltAxis);
	obs_data_set_int(d, "zoom_axis", zoomAxis);
	obs_data_set_bool(d, "inv_pan_axis", invPanAxis);
	obs_data_set_bool(d, "inv_tilt_axis", invTiltAxis);
	obs_data_set_bool(d, "inv_zoom_axis", invZoomAxis);
	obs_data_set_bool(d, "invert_cam_pan", invertCamPan);
	obs_data_set_bool(d, "invert_cam_tilt", invertCamTilt);
	obs_data_set_int(d, "deadzone", deadzone);
	obs_data_set_bool(d, "fine_curve", fineCurve);
	obs_data_set_bool(d, "slow_when_zoomed", slowWhenZoomed);
	obs_data_set_int(d, "speed", speed);
	obs_data_set_int(d, "pt_mode", ptMode);

	obs_data_array_t *barr = obs_data_array_create();
	for (int i = 0; i < ActCount; ++i) {
		obs_data_t *it = obs_data_create();
		obs_data_set_int(it, "b", buttons[i]);
		obs_data_array_push_back(barr, it);
		obs_data_release(it);
	}
	obs_data_set_array(d, "buttons", barr);
	obs_data_array_release(barr);

	obs_data_array_t *parr = obs_data_array_create();
	for (int i = 0; i < kPresetCount; ++i) {
		obs_data_t *it = obs_data_create();
		obs_data_set_bool(it, "valid", presets[i].valid);
		obs_data_set_int(it, "pan", presets[i].pan);
		obs_data_set_int(it, "tilt", presets[i].tilt);
		obs_data_set_int(it, "zoom", presets[i].zoom);
		obs_data_array_push_back(parr, it);
		obs_data_release(it);
	}
	obs_data_set_array(d, "presets", parr);
	obs_data_array_release(parr);

	obs_data_save_json_safe(d, file.c_str(), "tmp", "bak");
	obs_data_release(d);
}
