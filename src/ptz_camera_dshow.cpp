// DirectShow / UVC backend. All COM work happens on a dedicated worker thread
// so the OBS UI thread never blocks on a slow USB control transfer.

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <dshow.h>
#include <oleauto.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>

#include "ptz_camera.hpp"

namespace {

using Clock = std::chrono::steady_clock;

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

	void setVelocity(float pan, float tilt, float zoom) override
	{
		std::lock_guard<std::mutex> lk(m_);
		velPan_ = pan;
		velTilt_ = tilt;
		velZoom_ = zoom;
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
	void setAutofocus(bool on) override { push({Cmd::Autofocus, 0, 0, 0, on}); }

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

		CameraState st;
		st.panRange = readRange(cc.p, CameraControl_Pan);
		st.tiltRange = readRange(cc.p, CameraControl_Tilt);
		st.zoomRange = readRange(cc.p, CameraControl_Zoom);
		if (!st.panRange.valid && !st.tiltRange.valid && !st.zoomRange.valid) {
			finishOpen(false, "Camera reports no pan, tilt or zoom range");
			return;
		}
		AxisRange focusRange = readRange(cc.p, CameraControl_Focus);
		long fl = 0, dummy = 0;
		st.autofocusSupported = focusRange.valid;
		if (focusRange.valid && readValue(cc.p, CameraControl_Focus, dummy, &fl))
			st.autofocus = (fl & CameraControl_Flags_Auto) != 0;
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

		double tp = st.pan, tt = st.tilt, tz = st.zoom; // integrated targets
		long sentP = st.pan, sentT = st.tilt, sentZ = st.zoom;
		bool movingP = false, movingT = false, movingZ = false;
		int failures = 0;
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

		while (true) {
			std::deque<Cmd> cmds;
			float vp, vt, vz, speed;
			bool slow, invP, invT;
			{
				std::unique_lock<std::mutex> lk(m_);
				cv_.wait_for(lk, std::chrono::milliseconds(30), [&] { return stop_ || !cmds_.empty(); });
				if (stop_)
					break;
				cmds.swap(cmds_);
				vp = velPan_;
				vt = velTilt_;
				vz = velZoom_;
				speed = speed_;
				slow = slowZoomed_;
				invP = invPan_;
				invT = invTilt_;
			}
			auto now = Clock::now();
			double dt = std::min(0.1, std::chrono::duration<double>(now - last).count());
			last = now;

			for (const Cmd &c : cmds) {
				switch (c.type) {
				case Cmd::MoveTo:
					if (st.panRange.valid) {
						tp = snap(st.panRange, static_cast<double>(c.pan));
						sentP = static_cast<long>(tp);
						set(CameraControl_Pan, sentP);
					}
					if (st.tiltRange.valid) {
						tt = snap(st.tiltRange, static_cast<double>(c.tilt));
						sentT = static_cast<long>(tt);
						set(CameraControl_Tilt, sentT);
					}
					if (st.zoomRange.valid) {
						tz = snap(st.zoomRange, static_cast<double>(c.zoom));
						sentZ = static_cast<long>(tz);
						set(CameraControl_Zoom, sentZ);
					}
					break;
				case Cmd::Home:
					if (st.panRange.valid) {
						tp = snap(st.panRange, static_cast<double>(st.panRange.def));
						sentP = static_cast<long>(tp);
						set(CameraControl_Pan, sentP);
					}
					if (st.tiltRange.valid) {
						tt = snap(st.tiltRange, static_cast<double>(st.tiltRange.def));
						sentT = static_cast<long>(tt);
						set(CameraControl_Tilt, sentT);
					}
					if (st.zoomRange.valid) {
						tz = snap(st.zoomRange, static_cast<double>(st.zoomRange.min));
						sentZ = static_cast<long>(tz);
						set(CameraControl_Zoom, sentZ);
					}
					break;
				case Cmd::Autofocus:
					if (focusRange.valid) {
						long cur = focusRange.min;
						readValue(cc.p, CameraControl_Focus, cur);
						set(CameraControl_Focus, cur,
						    c.flag ? CameraControl_Flags_Auto : CameraControl_Flags_Manual);
						std::lock_guard<std::mutex> lk(m_);
						state_.autofocus = c.flag;
					}
					break;
				}
			}

			// Pan/tilt speed is expressed in camera units per second at full stick, speed 1.0.
			double panSpan = st.panRange.valid ? double(st.panRange.max - st.panRange.min) : 0;
			double tiltSpan = st.tiltRange.valid ? double(st.tiltRange.max - st.tiltRange.min) : 0;
			double ptRate = std::max(panSpan, tiltSpan) / 10.0 * speed;
			double zoomRate = st.zoomRange.valid ? double(st.zoomRange.max - st.zoomRange.min) / 5.0 * speed : 0;
			if (slow && st.zoomRange.valid) {
				double zn = (tz - st.zoomRange.min) / double(st.zoomRange.max - st.zoomRange.min);
				ptRate *= 1.0 - 0.8 * std::clamp(zn, 0.0, 1.0);
			}
			if (invP)
				vp = -vp;
			if (invT)
				vt = -vt;

			bool wantP = std::fabs(vp) > 0.001f && st.panRange.valid;
			bool wantT = std::fabs(vt) > 0.001f && st.tiltRange.valid;
			bool wantZ = std::fabs(vz) > 0.001f && st.zoomRange.valid;

			// When a move starts, resync from the real position so we never jump.
			if (wantP && !movingP) {
				readValue(cc.p, CameraControl_Pan, sentP);
				tp = static_cast<double>(sentP);
			}
			if (wantT && !movingT) {
				readValue(cc.p, CameraControl_Tilt, sentT);
				tt = static_cast<double>(sentT);
			}
			if (wantZ && !movingZ) {
				readValue(cc.p, CameraControl_Zoom, sentZ);
				tz = static_cast<double>(sentZ);
			}
			movingP = wantP;
			movingT = wantT;
			movingZ = wantZ;

			if (wantP) {
				tp = std::clamp(tp + vp * ptRate * dt, double(st.panRange.min), double(st.panRange.max));
				long v = snap(st.panRange, tp);
				if (v != sentP && set(CameraControl_Pan, v))
					sentP = v;
			}
			if (wantT) {
				tt = std::clamp(tt + vt * ptRate * dt, double(st.tiltRange.min), double(st.tiltRange.max));
				long v = snap(st.tiltRange, tt);
				if (v != sentT && set(CameraControl_Tilt, v))
					sentT = v;
			}
			if (wantZ) {
				tz = std::clamp(tz + vz * zoomRate * dt, double(st.zoomRange.min), double(st.zoomRange.max));
				long v = snap(st.zoomRange, tz);
				if (v != sentZ && set(CameraControl_Zoom, v))
					sentZ = v;
			}

			// While moving, publish the commanded position immediately so a preset
			// saved right after letting go of the stick is accurate.
			if (wantP || wantT || wantZ) {
				std::lock_guard<std::mutex> lk(m_);
				if (wantP)
					state_.pan = sentP;
				if (wantT)
					state_.tilt = sentT;
				if (wantZ)
					state_.zoom = sentZ;
			}

			// Refresh the displayed position a few times a second.
			if (now - lastPoll > std::chrono::milliseconds(250)) {
				lastPoll = now;
				long p = sentP, t = sentT, z = sentZ;
				if (!wantP && st.panRange.valid)
					readValue(cc.p, CameraControl_Pan, p);
				if (!wantT && st.tiltRange.valid)
					readValue(cc.p, CameraControl_Tilt, t);
				if (!wantZ && st.zoomRange.valid)
					readValue(cc.p, CameraControl_Zoom, z);
				std::lock_guard<std::mutex> lk(m_);
				state_.pan = p;
				state_.tilt = t;
				state_.zoom = z;
			}

			if (failures >= 20) {
				std::lock_guard<std::mutex> lk(m_);
				state_.connected = false;
				state_.error = "Lost connection to the camera";
				break;
			}
		}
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

	float velPan_ = 0, velTilt_ = 0, velZoom_ = 0;
	float speed_ = 0.5f;
	bool slowZoomed_ = true;
	bool invPan_ = false, invTilt_ = false;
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
