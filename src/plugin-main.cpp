#include <obs-module.h>
#include <obs-frontend-api.h>
#include <plugin-support.h>

#include "ptz_dock.hpp"

OBS_DECLARE_MODULE()
OBS_MODULE_USE_DEFAULT_LOCALE(PLUGIN_NAME, "en-US")

bool obs_module_load(void)
{
	// OBS takes ownership of the widget and keeps it alive with the main window.
	auto *dock = new PtzDock();
	if (!obs_frontend_add_dock_by_id("ptz-pro2-control-dock", "PTZ Pro 2 Control", dock)) {
		obs_log(LOG_WARNING, "could not register the dock");
		delete dock;
		return false;
	}
	obs_log(LOG_INFO, "loaded (version %s)", PLUGIN_VERSION);
	return true;
}

void obs_module_unload(void)
{
	obs_log(LOG_INFO, "unloaded");
}
