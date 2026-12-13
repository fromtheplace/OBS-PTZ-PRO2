// DirectShow / UVC backend. All COM work happens on a dedicated worker thread
// so the OBS UI thread never blocks on a slow USB control transfer.
//
// Pan/tilt on the Logitech PTZ Pro 2 is driven the way Logitech-camera tools do it on
// Windows: IAMCameraControl::Set() with the kernel-streaming PAN_RELATIVE (10) and
// TILT_RELATIVE (11) property ids, value +1 / -1 to start moving and 0 to stop.
// Speed is controlled by duty-cycling those commands. Zoom and focus are absolute.

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <dshow.h>
#include <oleauto.h>

#include <util/base.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <mutex>
#include <thread>

#include "ptz_camera.hpp"

#define LOG_TAG "[ptz-pro2-control] "

namespace {

using Clock = std::chrono::steady_clock;

// KSPROPERTY_CAMERACONTROL_* ids that IAMCameraControl forwards unchanged.
constexpr long kPropPanRelative = 10;
constexpr long kPropTiltRelative = 11;

const char *const kPropNames[] = {"Pan",        "Tilt",         "Roll",         "Zoom",        "Exposure",
				  "Iris",       "Focus",        "ScanMode",     "Privacy",     "PanTilt",
				  "PanRelative", "TiltRelative", "RollRelative", "ZoomRelative", "ExposureRelative",
				  "IrisRelative", "FocusRelative", "PanTiltRelative", "FocalLength"};

template<class T> struct Com {
	T *p = nullptr;
	Com() = default;
	Com(const Com &) = delete;
	Com &operator=(const Com &) = delete;
	~Com() { reset(); }
	void reset()
	{
		if (p) {
			p->Release();
			p = nullptr;
		}
	}
	T **operator&()
	{
		reset();
		return &p;
	}
	T *operator->() const { return p; }
	explicit operator bool() const { return p != nullptr; }
};

struct ComInit {
	bool uninit = false;
	ComInit()
	{
		HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
		// RPC_E_CHANGED_MODE means this thread already has COM in another mode: still usable.
		uninit = SUCCEEDED(hr);
	}
	~ComInit()
	{
		if (uninit)
			CoUninitialize();
	}
};

std::string wideToUtf8(const wchar_t *w)
{
	if (!w || !*w)
		return {};
	int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
	if (n <= 1)
		return {};
	std::string s(static_cast<size_t>(n - 1), '\0');
	WideCharToMultiByte(CP_UTF8, 0, w, -1, s.data(), n, nullptr, nullptr);
	return s;
}

std::string readProp(IPropertyBag *bag, const wchar_t *name)
{
	VARIANT v;
	VariantInit(&v);
	std::string out;
	if (SUCCEEDED(bag->Read(name, &v, nullptr)) && v.vt == VT_BSTR)
		out = wideToUtf8(v.bstrVal);
	VariantClear(&v);
	return out;
}

// Calls fn(moniker, name, path) for each video capture device until fn returns true.
template<class Fn> void forEachVideoDevice(Fn fn)
{
	Com<ICreateDevEnum> devEnum;
	if (FAILED(CoCreateInstance(CLSID_SystemDeviceEnum, nullptr, CLSCTX_INPROC_SERVER, IID_ICreateDevEnum,
				    reinterpret_cast<void **>(&devEnum))))
		return;
	Com<IEnumMoniker> en;
	if (devEnum->CreateClassEnumerator(CLSID_VideoInputDeviceCategory, &en, 0) != S_OK)
		return;
	for (;;) {
		Com<IMoniker> mon;
		if (en->Next(1, &mon, nullptr) != S_OK)
			break;
		Com<IPropertyBag> bag;
		if (FAILED(mon->BindToStorage(nullptr, nullptr, IID_IPropertyBag, reinterpret_cast<void **>(&bag))))
			continue;
		std::string name = readProp(bag.p, L"FriendlyName");
		std::string path = readProp(bag.p, L"DevicePath");
		if (path.empty())
			path = name;
		if (fn(mon.p, name, path))
			return;
	}
}

class DShowCamera : public PtzCamera {
public:
	~DShowCamera() override { close(); }

	bool open(const std::string &devicePath, std::string &err) override
	{
		close();
		{
			std::lock_guard<std::mutex> lk(m_);
			stop_ = false;
			ready_ = false;
			openOk_ = false;
			openErr_.clear();
			cmds_.clear();
			focusPending_ = false;
			state_ = CameraState();
		}
		path_ = devicePath;
		thread_ = std::thread(&DShowCamera::run, this);

		std::unique_lock<std::mutex> lk(m_);
		bool done = cv_.wait_for(lk, std::chrono::seconds(6), [&] { return ready_; });
		if (!done) {
			err = "Timed out opening the camera";
			lk.unlock();
			close();
			return false;
		}
		if (!openOk_) {
			err = openErr_;
			lk.unlock();
			close();
			return false;
		}
		return true;
	}

	void close() override
	{
		{
			std::lock_guard<std::mutex> lk(m_);
			stop_ = true;
		}
		cv_.notify_all();
		if (thread_.joinable())
			thread_.join();
		std::lock_guard<std::mutex> lk(m_);
		state_.connected = false;
	}

	bool isOpen() const override
	{
		std::lock_guard<std::mutex> lk(m_);
		return state_.connected;
	}

	void setVelocity(float pan, float tilt, float zoom, float focus) override
	{
		std::lock_guard<std::mutex> lk(m_);
		velPan_ = pan;
		velTilt_ = tilt;
		velZoom_ = zoom;
		velFocus_ = focus;
	}

	void setPtMode(int mode) override
	{
		std::lock_guard<std::mutex> lk(m_);
		ptMode_ = mode;
	}

	void setSpeed(float scale, bool slowWhenZoomed) override
	{
		std::lock_guard<std::mutex> lk(m_);
		speed_ = std::clamp(scale, 0.02f, 1.0f);
		slowZoomed_ = slowWhenZoomed;
	}

	void invert(bool pan, bool tilt) override
	{
		std::lock_guard<std::mutex> lk(m_);
		invPan_ = pan;
		invTilt_ = tilt;
	}

	void moveTo(long pan, long tilt, long zoom) override
	{
		push({Cmd::MoveTo, pan, tilt, zoom, false});
	}
	void home() override { push({Cmd::Home, 0, 0, 0, false}); }

	void setAutofocus(bool on) override
	{
		{
			std::lock_guard<std::mutex> lk(m_);
			state_.autofocus = on; // optimistic, so the UI does not flicker
		}
		push({Cmd::Autofocus, 0, 0, 0, on});
	}

	void setFocus(long value) override
	{
		{
			std::lock_guard<std::mutex> lk(m_);
			focusTarget_ = value;
			focusPending_ = true;
			state_.autofocus = false;
		}
		cv_.notify_all();
	}

	CameraState state() const override
	{
		std::lock_guard<std::mutex> lk(m_);
		return state_;
	}

private:
	struct Cmd {
		enum Type { MoveTo, Home, Autofocus } type;
		long pan, tilt, zoom;
		bool flag;
	};

	void push(const Cmd &c)
	{
		{
			std::lock_guard<std::mutex> lk(m_);
			cmds_.push_back(c);
		}
		cv_.notify_all();
	}

	static AxisRange readRange(IAMCameraControl *cc, long prop)
	{
		AxisRange r;
		long mn = 0, mx = 0, st = 1, df = 0, fl = 0;
		if (SUCCEEDED(cc->GetRange(prop, &mn, &mx, &st, &df, &fl)) && mx > mn) {
			r.min = mn;
			r.max = mx;
			r.step = st > 0 ? st : 1;
			r.def = df;
			r.valid = true;
		}
		return r;
	}

	static bool readValue(IAMCameraControl *cc, long prop, long &val, long *flags = nullptr)
	{
		long v = 0, f = 0;
		if (FAILED(cc->Get(prop, &v, &f)))
			return false;
		val = v;
		if (flags)
			*flags = f;
		return true;
	}

	static long snap(const AxisRange &r, double v)
	{
		v = std::clamp(v, static_cast<double>(r.min), static_cast<double>(r.max));
		double steps = std::round((v - r.min) / static_cast<double>(r.step));
		return std::clamp(r.min + static_cast<long>(steps) * r.step, r.min, r.max);
	}

	// Writes every camera-control property the driver exposes to the OBS log. This is the
	// quickest way to see what a particular camera and driver combination supports.
	static void logCapabilities(IAMCameraControl *cc)
	{
		for (long p = 0; p <= 18; ++p) {
			long mn = 0, mx = 0, st = 0, df = 0, fl = 0, v = 0, gf = 0;
			HRESULT hr = cc->GetRange(p, &mn, &mx, &st, &df, &fl);
			HRESULT hg = cc->Get(p, &v, &gf);
			blog(LOG_INFO, LOG_TAG "prop %2ld %-16s GetRange=0x%08lX [%ld..%ld step %ld def %ld] Get=0x%08lX val=%ld",
			     p, kPropNames[p], static_cast<unsigned long>(hr), mn, mx, st, df, static_cast<unsigned long>(hg),
			     v);
		}
	}

	void finishOpen(bool ok, const std::string &err)
	{
		{
			std::lock_guard<std::mutex> lk(m_);
			openOk_ = ok;
			openErr_ = err;
			ready_ = true;
			state_.connected = ok;
			state_.error = ok ? "" : err;
		}
		cv_.notify_all();
	}

	void run()
	{
		ComInit com;

		Com<IBaseFilter> filter;
		forEachVideoDevice([&](IMoniker *mon, const std::string &, const std::string &p) {
			if (p != path_)
				return false;
			mon->BindToObject(nullptr, nullptr, IID_IBaseFilter, reinterpret_cast<void **>(&filter));
			return true;
		});
		if (!filter) {
			finishOpen(false, "Camera not found. Is it plugged in and powered?");
			return;
		}

		Com<IAMCameraControl> cc;
		if (FAILED(filter->QueryInterface(IID_IAMCameraControl, reinterpret_cast<void **>(&cc)))) {
			finishOpen(false, "This device does not expose camera controls");
			return;
		}

		logCapabilities(cc.p);

		CameraState st;
		st.panRange = readRange(cc.p, CameraControl_Pan);
		st.tiltRange = readRange(cc.p, CameraControl_Tilt);
		st.zoomRange = readRange(cc.p, CameraControl_Zoom);
		st.focusRange = readRange(cc.p, CameraControl_Focus);

		// Probe relative pan/tilt by sending a harmless "stop" command.
		HRESULT hrPanRel = cc->Set(kPropPanRelative, 0, 0);
		HRESULT hrTiltRel = cc->Set(kPropTiltRelative, 0, 0);
		st.relativeAvailable = SUCCEEDED(hrPanRel) && SUCCEEDED(hrTiltRel);
		blog(LOG_INFO, LOG_TAG "relative pan/tilt probe: pan=0x%08lX tilt=0x%08lX -> %s",
		     static_cast<unsigned long>(hrPanRel), static_cast<unsigned long>(hrTiltRel),
		     st.relativeAvailable ? "available" : "NOT available");

		if (!st.relativeAvailable && !st.panRange.valid && !st.tiltRange.valid && !st.zoomRange.valid) {
			finishOpen(false, "Camera reports no pan, tilt or zoom control");
			return;
		}

		long fl = 0, dummy = 0;
		st.autofocusSupported = st.focusRange.valid;
		if (st.focusRange.valid && readValue(cc.p, CameraControl_Focus, dummy, &fl)) {
			st.autofocus = (fl & CameraControl_Flags_Auto) != 0;
			st.focus = dummy;
		}
		if (st.panRange.valid)
			readValue(cc.p, CameraControl_Pan, st.pan);
		if (st.tiltRange.valid)
			readValue(cc.p, CameraControl_Tilt, st.tilt);
		if (st.zoomRange.valid)
			readValue(cc.p, CameraControl_Zoom, st.zoom);
		st.connected = true;
		{
			std::lock_guard<std::mutex> lk(m_);
			state_ = st;
		}
		finishOpen(true, "");

		double tp = st.pan, tt = st.tilt, tz = st.zoom, tf = st.focus; // integrated absolute targets
		long sentP = st.pan, sentT = st.tilt, sentZ = st.zoom, sentF = st.focus;
		bool movingP = false, movingT = false, movingZ = false, movingF = false;
		int relDir[2] = {0, 0};  // currently commanded relative direction for pan, tilt
		double relAcc[2] = {0, 0}; // duty-cycle accumulators
		int failures = 0;
		bool loggedAbsFail = false;
		auto last = Clock::now();
		auto lastPoll = last;

		auto set = [&](long prop, long val, long flags = CameraControl_Flags_Manual) {
			HRESULT hr = cc->Set(prop, val, flags);
			if (FAILED(hr))
				++failures;
			else
				failures = 0;
			return SUCCEEDED(hr);
		};
		auto stopRelative = [&]() {
			if (relDir[0] != 0 && set(kPropPanRelative, 0, 0))
				relDir[0] = 0;
			if (relDir[1] != 0 && set(kPropTiltRelative, 0, 0))
				relDir[1] = 0;
			relAcc[0] = relAcc[1] = 0;
		};

		while (true) {
			std::deque<Cmd> cmds;
			float vp, vt, vz, vf, speed;
			bool slow, invP, invT, focusPending;
			long focusTarget;
			int mode;
			bool relMoving = relDir[0] != 0 || relDir[1] != 0;
			{
				std::unique_lock<std::mutex> lk(m_);
				// Tick faster while pan/tilt may be pulsing.
				const auto tick = std::chrono::milliseconds(
					(std::fabs(velPan_) > 0.001f || std::fabs(velTilt_) > 0.001f || relMoving) ? 20 : 30);
				cv_.wait_for(lk, tick, [&] { return stop_ || !cmds_.empty() || focusPending_; });
				if (stop_)
					break;
				cmds.swap(cmds_);
				vp = velPan_;
				vt = velTilt_;
				vz = velZoom_;
				vf = velFocus_;
				speed = speed_;
				slow = slowZoomed_;
				invP = invPan_;
				invT = invTilt_;
				mode = ptMode_;
				focusPending = focusPending_;
				focusTarget = focusTarget_;
				focusPending_ = false;
			}
			auto now = Clock::now();
			double dt = std::min(0.1, std::chrono::duration<double>(now - last).count());
			last = now;

			const bool useRel = (mode == PtRelative) || (mode == PtAuto && st.relativeAvailable);
			{
				std::lock_guard<std::mutex> lk(m_);
				state_.usingRelative = useRel;
			}

			for (const Cmd &c : cmds) {
				switch (c.type) {
				case Cmd::MoveTo:
				case Cmd::Home: {
					stopRelative();
					const bool home = c.type == Cmd::Home;
					if (st.panRange.valid) {
						tp = snap(st.panRange, home ? double(st.panRange.def) : double(c.pan));
						sentP = static_cast<long>(tp);
						if (!set(CameraControl_Pan, sentP) && !loggedAbsFail) {
							blog(LOG_WARNING, LOG_TAG "absolute pan Set failed");
							loggedAbsFail = true;
						}
					}
					if (st.tiltRange.valid) {
						tt = snap(st.tiltRange, home ? double(st.tiltRange.def) : double(c.tilt));
						sentT = static_cast<long>(tt);
						set(CameraControl_Tilt, sentT);
					}
					if (st.zoomRange.valid) {
						tz = snap(st.zoomRange, home ? double(st.zoomRange.min) : double(c.zoom));
						sentZ = static_cast<long>(tz);
						set(CameraControl_Zoom, sentZ);
					}
					break;
				}
				case Cmd::Autofocus:
					if (st.focusRange.valid) {
						long cur = st.focusRange.min;
						readValue(cc.p, CameraControl_Focus, cur);
						set(CameraControl_Focus, cur,
						    c.flag ? CameraControl_Flags_Auto : CameraControl_Flags_Manual);
					}
					break;
				}
			}

			if (focusPending && st.focusRange.valid) {
				tf = snap(st.focusRange, static_cast<double>(focusTarget));
				sentF = static_cast<long>(tf);
				set(CameraControl_Focus, sentF, CameraControl_Flags_Manual);
				std::lock_guard<std::mutex> lk(m_);
				state_.focus = sentF;
				state_.autofocus = false;
			}

			if (invP)
				vp = -vp;
			if (invT)
				vt = -vt;

			double zn = 0.0;
			if (st.zoomRange.valid)
				zn = std::clamp((tz - st.zoomRange.min) / double(st.zoomRange.max - st.zoomRange.min), 0.0, 1.0);

			// ---- pan / tilt ----
			bool absP = false, absT = false;
			if (useRel) {
				// Relative (speed) commands: duty-cycle +/-1 pulses so the stick sets the speed.
				const double slowFactor = slow ? 1.0 - 0.7 * zn : 1.0;
				const double gain = (0.25 + 0.75 * speed) * slowFactor;
				const float v[2] = {vp, vt};
				const long props[2] = {kPropPanRelative, kPropTiltRelative};
				for (int a = 0; a < 2; ++a) {
					int want = 0;
					const double f = std::fabs(v[a]) * gain;
					if (f > 0.001) {
						relAcc[a] += f;
						if (relAcc[a] >= 1.0) {
							relAcc[a] -= 1.0;
							want = v[a] > 0 ? 1 : -1;
						}
					} else {
						relAcc[a] = 0;
					}
					if (want != relDir[a] && set(props[a], want, 0))
						relDir[a] = want;
				}
				movingP = movingT = false;
			} else {
				stopRelative();
				// Absolute positioning: integrate the stick into a target position.
				const double panSpan = st.panRange.valid ? double(st.panRange.max - st.panRange.min) : 0;
				const double tiltSpan = st.tiltRange.valid ? double(st.tiltRange.max - st.tiltRange.min) : 0;
				double ptRate = std::max(panSpan, tiltSpan) / 10.0 * speed;
				if (slow)
					ptRate *= 1.0 - 0.8 * zn;
				absP = std::fabs(vp) > 0.001f && st.panRange.valid;
				absT = std::fabs(vt) > 0.001f && st.tiltRange.valid;
				if (absP && !movingP) {
					readValue(cc.p, CameraControl_Pan, sentP);
					tp = static_cast<double>(sentP);
				}
				if (absT && !movingT) {
					readValue(cc.p, CameraControl_Tilt, sentT);
					tt = static_cast<double>(sentT);
				}
				movingP = absP;
				movingT = absT;
				if (absP) {
					tp = std::clamp(tp + vp * ptRate * dt, double(st.panRange.min), double(st.panRange.max));
					long nv = snap(st.panRange, tp);
					if (nv != sentP && set(CameraControl_Pan, nv))
						sentP = nv;
				}
				if (absT) {
					tt = std::clamp(tt + vt * ptRate * dt, double(st.tiltRange.min), double(st.tiltRange.max));
					long nv = snap(st.tiltRange, tt);
					if (nv != sentT && set(CameraControl_Tilt, nv))
						sentT = nv;
				}
			}

			// ---- zoom (absolute) ----
			const bool wantZ = std::fabs(vz) > 0.001f && st.zoomRange.valid;
			if (wantZ && !movingZ) {
				readValue(cc.p, CameraControl_Zoom, sentZ);
				tz = static_cast<double>(sentZ);
			}
			movingZ = wantZ;
			if (wantZ) {
				const double zoomRate = double(st.zoomRange.max - st.zoomRange.min) / 5.0 * speed;
				tz = std::clamp(tz + vz * zoomRate * dt, double(st.zoomRange.min), double(st.zoomRange.max));
				long nv = snap(st.zoomRange, tz);
				if (nv != sentZ && set(CameraControl_Zoom, nv))
					sentZ = nv;
			}

			// ---- focus (absolute, manual) ----
			const bool wantF = std::fabs(vf) > 0.001f && st.focusRange.valid;
			if (wantF && !movingF) {
				long ff = 0;
				readValue(cc.p, CameraControl_Focus, sentF, &ff);
				tf = static_cast<double>(sentF);
				if (ff & CameraControl_Flags_Auto) { // moving focus by hand switches autofocus off
					set(CameraControl_Focus, sentF, CameraControl_Flags_Manual);
					std::lock_guard<std::mutex> lk(m_);
					state_.autofocus = false;
				}
			}
			movingF = wantF;
			if (wantF) {
				const double focusRate = double(st.focusRange.max - st.focusRange.min) / 5.0;
				tf = std::clamp(tf + vf * focusRate * dt, double(st.focusRange.min), double(st.focusRange.max));
				long nv = snap(st.focusRange, tf);
				if (nv != sentF && set(CameraControl_Focus, nv, CameraControl_Flags_Manual))
					sentF = nv;
			}

			// Publish positions we commanded while moving so presets saved right after are accurate.
			if (absP || absT || wantZ || wantF) {
				std::lock_guard<std::mutex> lk(m_);
				if (absP)
					state_.pan = sentP;
				if (absT)
					state_.tilt = sentT;
				if (wantZ)
					state_.zoom = sentZ;
				if (wantF)
					state_.focus = sentF;
			}

			// Refresh the displayed position a few times a second.
			if (now - lastPoll > std::chrono::milliseconds(250)) {
				lastPoll = now;
				long p = sentP, t = sentT, z = sentZ, f = sentF;
				if (!absP && st.panRange.valid)
					readValue(cc.p, CameraControl_Pan, p);
				if (!absT && st.tiltRange.valid)
					readValue(cc.p, CameraControl_Tilt, t);
				if (!wantZ && st.zoomRange.valid)
					readValue(cc.p, CameraControl_Zoom, z);
				long ffl = 0;
				if (!wantF && st.focusRange.valid)
					readValue(cc.p, CameraControl_Focus, f, &ffl);
				std::lock_guard<std::mutex> lk(m_);
				state_.pan = p;
				state_.tilt = t;
				state_.zoom = z;
				if (!wantF) {
					state_.focus = f;
					if (st.focusRange.valid)
						state_.autofocus = (ffl & CameraControl_Flags_Auto) != 0;
				}
			}

			if (failures >= 20) {
				std::lock_guard<std::mutex> lk(m_);
				state_.connected = false;
				state_.error = "Lost connection to the camera";
				break;
			}
		}

		// Never leave the motors running.
		stopRelative();
	}

	mutable std::mutex m_;
	std::condition_variable cv_;
	std::thread thread_;
	std::string path_;

	bool stop_ = false;
	bool ready_ = false;
	bool openOk_ = false;
	std::string openErr_;
	std::deque<Cmd> cmds_;
	CameraState state_;

	float velPan_ = 0, velTilt_ = 0, velZoom_ = 0, velFocus_ = 0;
	float speed_ = 0.5f;
	bool slowZoomed_ = true;
	bool invPan_ = false, invTilt_ = false;
	int ptMode_ = PtAuto;
	bool focusPending_ = false;
	long focusTarget_ = 0;
};

} // namespace

std::vector<CameraInfo> PtzCamera::enumerate()
{
	ComInit com;
	std::vector<CameraInfo> out;
	forEachVideoDevice([&](IMoniker *, const std::string &name, const std::string &path) {
		out.push_back({name, path});
		return false;
	});
	return out;
}

std::unique_ptr<PtzCamera> PtzCamera::create()
{
	return std::make_unique<DShowCamera>();
}
