#include "ptz_dock.hpp"

#include <obs-module.h>
#include <util/base.h>

#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QCursor>
#include <QDialogButtonBox>
#include <QGridLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QMenu>
#include <QProgressBar>
#include <QPushButton>
#include <QScrollArea>
#include <QSizePolicy>
#include <QSlider>
#include <QTimer>
#include <QVBoxLayout>

#include <algorithm>
#include <cmath>

namespace {

QPushButton *makePadButton(const QString &text, QWidget *parent)
{
	auto *b = new QPushButton(text, parent);
	b->setMinimumSize(40, 40);
	b->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
	b->setFocusPolicy(Qt::NoFocus);
	QFont f = b->font();
	f.setPointSize(f.pointSize() + 4);
	b->setFont(f);
	return b;
}

QString buttonText(int b)
{
	return b >= 0 ? QString("Button %1").arg(b + 1) : QString("Not set");
}

} // namespace

// ---------------------------------------------------------------------------
// PtzDock
// ---------------------------------------------------------------------------

PtzDock::PtzDock(QWidget *parent) : QWidget(parent)
{
	cfg_.load();
	camera_ = PtzCamera::create();
	buildUi();
	applyVelocity();
	configChanged();
	refreshCameras();
	refreshJoysticks();

	pollTimer_ = new QTimer(this);
	pollTimer_->setInterval(16);
	connect(pollTimer_, &QTimer::timeout, this, &PtzDock::poll);
	pollTimer_->start();

	slowTimer_ = new QTimer(this);
	slowTimer_->setInterval(250);
	connect(slowTimer_, &QTimer::timeout, this, &PtzDock::slowTick);
	slowTimer_->start();

	QTimer::singleShot(1500, this, &PtzDock::autoConnect);
}

PtzDock::~PtzDock()
{
	if (pollTimer_)
		pollTimer_->stop();
	if (slowTimer_)
		slowTimer_->stop();
	cfg_.save();
	if (camera_) {
		camera_->setVelocity(0, 0, 0, 0);
		camera_->close();
	}
}

void PtzDock::buildUi()
{
	auto *root = new QVBoxLayout(this);
	root->setContentsMargins(6, 6, 6, 6);
	root->setSpacing(6);

	// camera row
	auto *camRow = new QHBoxLayout();
	cameraCombo_ = new QComboBox(this);
	cameraCombo_->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
	cameraCombo_->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
	cameraCombo_->setMinimumContentsLength(12);
	refreshBtn_ = new QPushButton(QString::fromUtf8("\xE2\x9F\xB3"), this); // ⟳
	refreshBtn_->setToolTip(tr("Rescan cameras"));
	refreshBtn_->setFixedWidth(32);
	connectBtn_ = new QPushButton(tr("Connect"), this);
	camRow->addWidget(cameraCombo_, 1);
	camRow->addWidget(refreshBtn_);
	camRow->addWidget(connectBtn_);
	root->addLayout(camRow);
	connect(refreshBtn_, &QPushButton::clicked, this, &PtzDock::refreshCameras);
	connect(connectBtn_, &QPushButton::clicked, this, &PtzDock::onConnectClicked);

	// pad
	auto *pad = new QGridLayout();
	pad->setSpacing(4);
	struct Arrow {
		const char *glyph;
		int row, col;
		float pan, tilt;
	};
	const Arrow arrows[] = {
		{"\xE2\x86\x96", 0, 0, -1, 1}, {"\xE2\x86\x91", 0, 1, 0, 1},  {"\xE2\x86\x97", 0, 2, 1, 1},  // ↖ ↑ ↗
		{"\xE2\x86\x90", 1, 0, -1, 0},                                {"\xE2\x86\x92", 1, 2, 1, 0},   // ← →
		{"\xE2\x86\x99", 2, 0, -1, -1}, {"\xE2\x86\x93", 2, 1, 0, -1}, {"\xE2\x86\x98", 2, 2, 1, -1}, // ↙ ↓ ↘
	};
	for (const Arrow &a : arrows) {
		QPushButton *b = makePadButton(QString::fromUtf8(a.glyph), this);
		pad->addWidget(b, a.row, a.col);
		const float pan = a.pan, tilt = a.tilt;
		connect(b, &QPushButton::pressed, this, [this, pan, tilt] {
			uiPan_ = pan;
			uiTilt_ = tilt;
			applyVelocity();
		});
		connect(b, &QPushButton::released, this, [this] {
			uiPan_ = 0;
			uiTilt_ = 0;
			applyVelocity();
		});
	}
	QPushButton *home = makePadButton(QString::fromUtf8("\xE2\x8C\x82"), this); // ⌂
	home->setToolTip(tr("Home: centre the camera and zoom fully out"));
	pad->addWidget(home, 1, 1);
	connect(home, &QPushButton::clicked, this, [this] { camera_->home(); });

	QPushButton *zin = makePadButton("+", this);
	QPushButton *zout = makePadButton(QString::fromUtf8("\xE2\x88\x92"), this); // −
	zin->setToolTip(tr("Zoom in"));
	zout->setToolTip(tr("Zoom out"));
	pad->addWidget(zin, 0, 3);
	pad->addWidget(zout, 1, 3);
	connect(zin, &QPushButton::pressed, this, [this] { uiZoom_ = 1; applyVelocity(); });
	connect(zin, &QPushButton::released, this, [this] { uiZoom_ = 0; applyVelocity(); });
	connect(zout, &QPushButton::pressed, this, [this] { uiZoom_ = -1; applyVelocity(); });
	connect(zout, &QPushButton::released, this, [this] { uiZoom_ = 0; applyVelocity(); });

	afBtn_ = makePadButton("AF", this);
	afBtn_->setCheckable(true);
	afBtn_->setChecked(true);
	afBtn_->setToolTip(tr("Autofocus on/off"));
	pad->addWidget(afBtn_, 2, 3);
	connect(afBtn_, &QPushButton::toggled, this, [this](bool on) { camera_->setAutofocus(on); });
	root->addLayout(pad, 1);

	// manual focus: [-] [slider] [+]  (moving any of these switches autofocus off)
	auto *focusRow = new QHBoxLayout();
	focusRow->addWidget(new QLabel(tr("Focus"), this));
	QPushButton *fminus = new QPushButton(QString::fromUtf8("\xE2\x88\x92"), this);
	QPushButton *fplus = new QPushButton("+", this);
	for (QPushButton *b : {fminus, fplus}) {
		b->setFixedWidth(30);
		b->setFocusPolicy(Qt::NoFocus);
	}
	fminus->setToolTip(tr("Lower focus value (hold). Switches autofocus off."));
	fplus->setToolTip(tr("Higher focus value (hold). Switches autofocus off."));
	focusSlider_ = new QSlider(Qt::Horizontal, this);
	focusSlider_->setRange(0, 255);
	focusSlider_->setEnabled(false);
	focusLabel_ = new QLabel("-", this);
	focusLabel_->setMinimumWidth(30);
	focusRow->addWidget(fminus);
	focusRow->addWidget(focusSlider_, 1);
	focusRow->addWidget(fplus);
	focusRow->addWidget(focusLabel_);
	root->addLayout(focusRow);
	connect(fminus, &QPushButton::pressed, this, [this] { uiFocus_ = -1; applyVelocity(); });
	connect(fminus, &QPushButton::released, this, [this] { uiFocus_ = 0; applyVelocity(); });
	connect(fplus, &QPushButton::pressed, this, [this] { uiFocus_ = 1; applyVelocity(); });
	connect(fplus, &QPushButton::released, this, [this] { uiFocus_ = 0; applyVelocity(); });
	// Programmatic updates use QSignalBlocker, so any valueChanged here came from the user.
	connect(focusSlider_, &QSlider::valueChanged, this, [this](int v) {
		focusLabel_->setText(QString::number(v));
		if (afBtn_->isChecked()) {
			QSignalBlocker b(afBtn_);
			afBtn_->setChecked(false);
		}
		camera_->setFocus(v);
	});

	// speed
	auto *speedRow = new QHBoxLayout();
	speedRow->addWidget(new QLabel(tr("Speed"), this));
	speedSlider_ = new QSlider(Qt::Horizontal, this);
	speedSlider_->setRange(5, 100);
	speedSlider_->setValue(cfg_.speed);
	speedLabel_ = new QLabel(QString("%1%").arg(cfg_.speed), this);
	speedLabel_->setMinimumWidth(36);
	speedRow->addWidget(speedSlider_, 1);
	speedRow->addWidget(speedLabel_);
	root->addLayout(speedRow);
	connect(speedSlider_, &QSlider::valueChanged, this, [this](int v) {
		cfg_.speed = v;
		speedLabel_->setText(QString("%1%").arg(v));
		camera_->setSpeed(v / 100.0f, cfg_.slowWhenZoomed);
	});
	connect(speedSlider_, &QSlider::sliderReleased, this, [this] { cfg_.save(); });

	// presets
	auto *presets = new QGridLayout();
	presets->setSpacing(4);
	for (int i = 0; i < kPresetCount; ++i) {
		auto *b = new QPushButton(QString::number(i + 1), this);
		b->setFocusPolicy(Qt::NoFocus);
		b->setContextMenuPolicy(Qt::CustomContextMenu);
		presets->addWidget(b, i / 4, i % 4);
		presetBtns_[i] = b;
		connect(b, &QPushButton::clicked, this, [this, i] { recallPreset(i); });
		connect(b, &QPushButton::customContextMenuRequested, this, [this, i](const QPoint &) {
			QMenu menu(this);
			QAction *save = menu.addAction(tr("Save current position as preset %1").arg(i + 1));
			QAction *clear = menu.addAction(tr("Clear preset %1").arg(i + 1));
			clear->setEnabled(cfg_.presets[i].valid);
			QAction *chosen = menu.exec(QCursor::pos());
			if (chosen == save)
				savePreset(i);
			else if (chosen == clear)
				clearPreset(i);
		});
	}
	root->addLayout(presets);
	refreshPresetButtons();

	// status + settings
	statusLabel_ = new QLabel(tr("Not connected"), this);
	statusLabel_->setWordWrap(true);
	root->addWidget(statusLabel_);
	auto *settingsBtn = new QPushButton(tr("Joystick and settings..."), this);
	root->addWidget(settingsBtn);
	connect(settingsBtn, &QPushButton::clicked, this, &PtzDock::openSettings);
	root->addStretch(0);
	setMinimumWidth(230);
}

void PtzDock::setStatus(const QString &text)
{
	if (statusLabel_)
		statusLabel_->setText(text);
}

void PtzDock::configChanged()
{
	camera_->setSpeed(cfg_.speed / 100.0f, cfg_.slowWhenZoomed);
	camera_->invert(cfg_.invertCamPan, cfg_.invertCamTilt);
	camera_->setPtMode(cfg_.ptMode);
	cfg_.save();
}

// ---- cameras ---------------------------------------------------------------

void PtzDock::refreshCameras()
{
	const std::string wantPath = cameraCombo_->count() ? cameraCombo_->currentData().toString().toStdString()
							   : cfg_.cameraPath;
	cameraCombo_->clear();
	const auto cams = PtzCamera::enumerate();
	int pick = -1;
	for (size_t i = 0; i < cams.size(); ++i) {
		cameraCombo_->addItem(QString::fromStdString(cams[i].name), QString::fromStdString(cams[i].path));
		if (pick < 0 && !wantPath.empty() && cams[i].path == wantPath)
			pick = static_cast<int>(i);
	}
	if (pick < 0) // same camera on another USB port: match by name
		for (size_t i = 0; i < cams.size() && pick < 0; ++i)
			if (!cfg_.cameraName.empty() && cams[i].name == cfg_.cameraName)
				pick = static_cast<int>(i);
	if (pick < 0) // first run: prefer the PTZ Pro 2
		for (size_t i = 0; i < cams.size() && pick < 0; ++i)
			if (cams[i].name.find("PTZ Pro") != std::string::npos)
				pick = static_cast<int>(i);
	if (pick < 0 && !cams.empty())
		pick = 0;
	if (pick >= 0)
		cameraCombo_->setCurrentIndex(pick);
	if (cams.empty())
		setStatus(tr("No cameras found. Check the USB cable and the camera's power adapter."));
}

void PtzDock::autoConnect()
{
	if (!camera_->isOpen() && cameraCombo_->count() > 0 && !cfg_.cameraPath.empty())
		connectCamera();
}

void PtzDock::onConnectClicked()
{
	if (camera_->isOpen())
		disconnectCamera();
	else
		connectCamera();
}

void PtzDock::connectCamera()
{
	if (cameraCombo_->count() == 0) {
		setStatus(tr("No camera selected."));
		return;
	}
	const std::string path = cameraCombo_->currentData().toString().toStdString();
	const std::string name = cameraCombo_->currentText().toStdString();
	setStatus(tr("Connecting..."));
	QApplication::setOverrideCursor(Qt::WaitCursor);
	std::string err;
	bool ok = camera_->open(path, err);
	QApplication::restoreOverrideCursor();
	if (!ok) {
		setStatus(tr("Could not connect: %1").arg(QString::fromStdString(err)));
		blog(LOG_WARNING, "[ptz-pro2-control] connect to '%s' failed: %s", name.c_str(), err.c_str());
		return;
	}
	blog(LOG_INFO, "[ptz-pro2-control] connected to '%s'", name.c_str());
	cfg_.cameraPath = path;
	cfg_.cameraName = name;
	configChanged();
	const CameraState s = camera_->state();
	afBtn_->setEnabled(s.autofocusSupported);
	{
		QSignalBlocker b(afBtn_);
		afBtn_->setChecked(s.autofocus);
	}
	if (s.focusRange.valid) {
		QSignalBlocker b(focusSlider_);
		focusSlider_->setRange(static_cast<int>(s.focusRange.min), static_cast<int>(s.focusRange.max));
		focusSlider_->setSingleStep(static_cast<int>(s.focusRange.step));
		focusSlider_->setValue(static_cast<int>(s.focus));
		focusLabel_->setText(QString::number(s.focus));
	}
	focusSlider_->setEnabled(s.focusRange.valid);
	connectBtn_->setText(tr("Disconnect"));
	wasConnected_ = true;
	lastSent_[0] = lastSent_[1] = lastSent_[2] = lastSent_[3] = 1e9f;
}

void PtzDock::disconnectCamera()
{
	camera_->setVelocity(0, 0, 0, 0);
	focusSlider_->setEnabled(false);
	camera_->close();
	connectBtn_->setText(tr("Connect"));
	setStatus(tr("Disconnected"));
	wasConnected_ = false;
}

// ---- movement --------------------------------------------------------------

float PtzDock::shape(float a, bool invert) const
{
	if (invert)
		a = -a;
	const float dz = std::clamp(cfg_.deadzone, 0, 60) / 100.0f;
	const float m = std::fabs(a);
	if (m <= dz)
		return 0.0f;
	float v = (m - dz) / (1.0f - dz);
	if (cfg_.fineCurve)
		v *= v;
	return a < 0 ? -v : v;
}

void PtzDock::applyVelocity()
{
	const float p = std::clamp(uiPan_ + joyPan_, -1.0f, 1.0f);
	const float t = std::clamp(uiTilt_ + joyTilt_, -1.0f, 1.0f);
	const float z = std::clamp(uiZoom_ + joyZoom_, -1.0f, 1.0f);
	const float f = std::clamp(uiFocus_ + joyFocus_, -1.0f, 1.0f);
	if (p == lastSent_[0] && t == lastSent_[1] && z == lastSent_[2] && f == lastSent_[3])
		return;
	lastSent_[0] = p;
	lastSent_[1] = t;
	lastSent_[2] = z;
	lastSent_[3] = f;
	camera_->setVelocity(p, t, z, f);
}

void PtzDock::poll()
{
	if (reader_.isOpen()) {
		JoyState s = reader_.read();
		if (!s.ok) {
			joy_ = JoyState();
			reader_.close();
			joyPan_ = joyTilt_ = joyZoom_ = joyFocus_ = 0;
			prevButtons_ = 0;
			applyVelocity();
			emit joystickListChanged();
		} else {
			joy_ = s;
			processJoystick(s);
		}
	}
}

void PtzDock::processJoystick(const JoyState &s)
{
	const uint32_t pressed = s.buttons & ~prevButtons_;
	prevButtons_ = s.buttons;

	// Learn modes swallow input so assignments do not trigger actions.
	if (learnAxis_ >= 0) {
		for (int i = 0; i < 6; ++i) {
			if (!s.hasAxis[i])
				continue;
			if (std::fabs(s.axis[i] - axisBaseline_[i]) > 0.5f) {
				if (learnAxis_ == 0)
					cfg_.panAxis = i;
				else if (learnAxis_ == 1)
					cfg_.tiltAxis = i;
				else
					cfg_.zoomAxis = i;
				learnAxis_ = -1;
				cfg_.save();
				emit learnFinished();
				break;
			}
		}
		joyPan_ = joyTilt_ = joyZoom_ = joyFocus_ = 0;
		applyVelocity();
		return;
	}
	if (learnButton_ >= 0) {
		for (int b = 0; b < 32; ++b) {
			if (pressed & (1u << b)) {
				for (int a = 0; a < ActCount; ++a) // one button, one action
					if (cfg_.buttons[a] == b)
						cfg_.buttons[a] = -1;
				cfg_.buttons[learnButton_] = b;
				learnButton_ = -1;
				cfg_.save();
				emit learnFinished();
				break;
			}
		}
		joyPan_ = joyTilt_ = joyZoom_ = joyFocus_ = 0;
		applyVelocity();
		return;
	}

	auto axisVal = [&](int axis, bool inv) -> float {
		if (axis < 0 || axis > 5 || !s.hasAxis[axis])
			return 0.0f;
		return shape(s.axis[axis], inv);
	};
	float pan = axisVal(cfg_.panAxis, cfg_.invPanAxis);
	float tilt = axisVal(cfg_.tiltAxis, cfg_.invTiltAxis);
	float zoom = axisVal(cfg_.zoomAxis, cfg_.invZoomAxis);

	if (s.povDegrees >= 0) { // hat acts as a slow digital pan/tilt
		const double rad = s.povDegrees * 3.14159265358979 / 180.0;
		const float hx = static_cast<float>(std::sin(rad));
		const float hy = static_cast<float>(std::cos(rad));
		if (std::fabs(hx) > 0.3f)
			pan += hx > 0 ? 0.5f : -0.5f;
		if (std::fabs(hy) > 0.3f)
			tilt += hy > 0 ? 0.5f : -0.5f;
	}

	auto held = [&](Action a) {
		const int b = cfg_.buttons[a];
		return b >= 0 && ((s.buttons >> b) & 1u);
	};
	auto edge = [&](Action a) {
		const int b = cfg_.buttons[a];
		return b >= 0 && ((pressed >> b) & 1u);
	};
	if (held(ActZoomIn))
		zoom += 0.8f;
	if (held(ActZoomOut))
		zoom -= 0.8f;
	float focus = 0.0f;
	if (held(ActFocusNear))
		focus -= 0.8f;
	if (held(ActFocusFar))
		focus += 0.8f;

	if (edge(ActHome))
		camera_->home();
	if (edge(ActAutofocus) && afBtn_->isEnabled())
		afBtn_->toggle();
	for (int i = 0; i < kPresetCount; ++i) {
		if (edge(static_cast<Action>(ActPreset1 + i))) {
			if (held(ActSaveModifier))
				savePreset(i);
			else
				recallPreset(i);
		}
	}

	joyPan_ = std::clamp(pan, -1.0f, 1.0f);
	joyTilt_ = std::clamp(tilt, -1.0f, 1.0f);
	joyZoom_ = std::clamp(zoom, -1.0f, 1.0f);
	joyFocus_ = std::clamp(focus, -1.0f, 1.0f);
	applyVelocity();
}

// ---- presets ---------------------------------------------------------------

void PtzDock::recallPreset(int i)
{
	if (!camera_->isOpen()) {
		setStatus(tr("Connect to the camera first."));
		return;
	}
	const Preset &p = cfg_.presets[i];
	if (!p.valid) {
		setStatus(tr("Preset %1 is empty. Right-click it to save the current position.").arg(i + 1));
		return;
	}
	camera_->moveTo(p.pan, p.tilt, p.zoom);
}

void PtzDock::savePreset(int i)
{
	if (!camera_->isOpen()) {
		setStatus(tr("Connect to the camera first."));
		return;
	}
	const CameraState s = camera_->state();
	cfg_.presets[i] = {true, s.pan, s.tilt, s.zoom};
	cfg_.save();
	refreshPresetButtons();
	setStatus(tr("Saved preset %1").arg(i + 1));
}

void PtzDock::clearPreset(int i)
{
	cfg_.presets[i] = Preset();
	cfg_.save();
	refreshPresetButtons();
}

void PtzDock::refreshPresetButtons()
{
	for (int i = 0; i < kPresetCount; ++i) {
		QPushButton *b = presetBtns_[i];
		if (!b)
			continue;
		const Preset &p = cfg_.presets[i];
		QFont f = b->font();
		f.setBold(p.valid);
		b->setFont(f);
		b->setText(p.valid ? QString("%1 \xE2\x97\x8F").arg(i + 1) : QString::number(i + 1)); // ●
		b->setToolTip(p.valid ? tr("Preset %1 (pan %2, tilt %3, zoom %4). Right-click to change.")
						.arg(i + 1)
						.arg(p.pan)
						.arg(p.tilt)
						.arg(p.zoom)
				      : tr("Preset %1 is empty. Right-click to save the current position.").arg(i + 1));
	}
}

// ---- joystick management ---------------------------------------------------

void PtzDock::refreshJoysticks(bool force)
{
	const bool wasOpen = reader_.isOpen();
	const size_t oldCount = joyDevices_.size();
	joyDevices_ = joystick::enumerate();
	if (!reader_.isOpen() && cfg_.joyName != "(none)") {
		int pick = -1;
		if (!cfg_.joyName.empty()) {
			for (const JoyDevice &d : joyDevices_)
				if (d.name == cfg_.joyName && (pick < 0 || d.id == cfg_.joyIndex))
					pick = d.id;
		} else if (!joyDevices_.empty()) {
			pick = joyDevices_.front().id;
		}
		if (pick >= 0 && reader_.open(pick)) {
			for (const JoyDevice &d : joyDevices_)
				if (d.id == pick) {
					cfg_.joyName = d.name;
					cfg_.joyIndex = d.id;
				}
		}
	}
	if (force || wasOpen != reader_.isOpen() || oldCount != joyDevices_.size())
		emit joystickListChanged();
}

void PtzDock::selectJoystick(int id)
{
	reader_.close();
	joyPan_ = joyTilt_ = joyZoom_ = joyFocus_ = 0;
	prevButtons_ = 0;
	joy_ = JoyState();
	if (id < 0) {
		cfg_.joyName = "(none)";
		cfg_.joyIndex = -1;
	} else if (reader_.open(id)) {
		for (const JoyDevice &d : joyDevices_)
			if (d.id == id) {
				cfg_.joyName = d.name;
				cfg_.joyIndex = d.id;
			}
	}
	cfg_.save();
	applyVelocity();
	emit joystickListChanged();
}

void PtzDock::beginButtonLearn(int action)
{
	learnAxis_ = -1;
	learnButton_ = action;
}

void PtzDock::beginAxisLearn(int which)
{
	learnButton_ = -1;
	for (int i = 0; i < 6; ++i)
		axisBaseline_[i] = joy_.axis[i];
	learnAxis_ = which;
}

void PtzDock::cancelLearn()
{
	learnButton_ = -1;
	learnAxis_ = -1;
}

// ---- status ----------------------------------------------------------------

void PtzDock::slowTick()
{
	const CameraState s = camera_->state();
	if (s.connected) {
		setStatus(tr("Pan/tilt: %1\nPan %2   Tilt %3   Zoom %4")
				  .arg(s.usingRelative ? tr("relative (speed)") : tr("absolute"))
				  .arg(s.pan)
				  .arg(s.tilt)
				  .arg(s.zoom));
		if (s.focusRange.valid && !focusSlider_->isSliderDown()) {
			QSignalBlocker b(focusSlider_);
			focusSlider_->setValue(static_cast<int>(s.focus));
			focusLabel_->setText(QString::number(s.focus));
		}
		if (s.autofocusSupported && afBtn_->isChecked() != s.autofocus) {
			QSignalBlocker b(afBtn_);
			afBtn_->setChecked(s.autofocus);
		}
	} else if (wasConnected_) {
		focusSlider_->setEnabled(false);
		// the worker gave up (unplugged or powered off)
		camera_->close();
		connectBtn_->setText(tr("Connect"));
		setStatus(QString::fromStdString(s.error.empty() ? "Camera disconnected" : s.error));
		wasConnected_ = false;
	}
	// Look for a joystick that was plugged in after OBS started (checked every ~2 s).
	if (!reader_.isOpen() && cfg_.joyName != "(none)" && ++slowCount_ % 8 == 0)
		refreshJoysticks(false);
}

void PtzDock::openSettings()
{
	PtzSettingsDialog dlg(this, this);
	dlg.exec();
}

// ---------------------------------------------------------------------------
// PtzSettingsDialog
// ---------------------------------------------------------------------------

PtzSettingsDialog::PtzSettingsDialog(PtzDock *dock, QWidget *parent) : QDialog(parent), dock_(dock)
{
	setWindowTitle(tr("PTZ Pro 2 joystick and settings"));
	setMinimumWidth(420);
	Config &cfg = dock_->config();

	auto *outer = new QVBoxLayout(this);
	auto *scrollHost = new QWidget(this);
	auto *root = new QVBoxLayout(scrollHost);
	auto *scroll = new QScrollArea(this);
	scroll->setWidgetResizable(true);
	scroll->setWidget(scrollHost);
	scroll->setFrameShape(QFrame::NoFrame);
	outer->addWidget(scroll, 1);
	setMinimumHeight(520);

	// --- joystick device + live view
	auto *devBox = new QGroupBox(tr("Joystick"), this);
	auto *devLay = new QVBoxLayout(devBox);
	auto *devRow = new QHBoxLayout();
	joyCombo_ = new QComboBox(devBox);
	auto *rescan = new QPushButton(tr("Rescan"), devBox);
	devRow->addWidget(joyCombo_, 1);
	devRow->addWidget(rescan);
	devLay->addLayout(devRow);
	auto *live = new QGridLayout();
	for (int i = 0; i < 6; ++i) {
		live->addWidget(new QLabel(QString::fromLatin1(joystick::kAxisNames[i]), devBox), i, 0);
		axisBars_[i] = new QProgressBar(devBox);
		axisBars_[i]->setRange(0, 200);
		axisBars_[i]->setValue(100);
		axisBars_[i]->setTextVisible(false);
		axisBars_[i]->setMaximumHeight(10);
		live->addWidget(axisBars_[i], i, 1);
	}
	live->setColumnStretch(1, 1);
	devLay->addLayout(live);
	buttonsLabel_ = new QLabel(tr("Buttons held: none"), devBox);
	devLay->addWidget(buttonsLabel_);
	root->addWidget(devBox);

	// --- axes
	auto *axBox = new QGroupBox(tr("Stick axes (click Learn, then move the stick)"), this);
	auto *axLay = new QGridLayout(axBox);
	const char *axRole[3] = {"Pan", "Tilt", "Zoom"};
	int *axCfg[3] = {&cfg.panAxis, &cfg.tiltAxis, &cfg.zoomAxis};
	bool *axInv[3] = {&cfg.invPanAxis, &cfg.invTiltAxis, &cfg.invZoomAxis};
	for (int r = 0; r < 3; ++r) {
		axLay->addWidget(new QLabel(tr(axRole[r]), axBox), r, 0);
		axisCombo_[r] = new QComboBox(axBox);
		for (int i = 0; i < 6; ++i)
			axisCombo_[r]->addItem(QString::fromLatin1(joystick::kAxisNames[i]));
		axisCombo_[r]->setCurrentIndex(*axCfg[r]);
		axLay->addWidget(axisCombo_[r], r, 1);
		axisInv_[r] = new QCheckBox(tr("Invert"), axBox);
		axisInv_[r]->setChecked(*axInv[r]);
		axLay->addWidget(axisInv_[r], r, 2);
		axisLearn_[r] = new QPushButton(tr("Learn"), axBox);
		axLay->addWidget(axisLearn_[r], r, 3);

		connect(axisCombo_[r], QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this, r, axCfg](int i) {
			if (building_)
				return;
			*axCfg[r] = i;
			dock_->configChanged();
		});
		connect(axisInv_[r], &QCheckBox::toggled, this, [this, r, axInv](bool on) {
			if (building_)
				return;
			*axInv[r] = on;
			dock_->configChanged();
		});
		connect(axisLearn_[r], &QPushButton::clicked, this, [this, r] {
			axisLearn_[r]->setText(tr("Move stick..."));
			dock_->beginAxisLearn(r);
		});
	}
	root->addWidget(axBox);

	// --- feel
	auto *feelBox = new QGroupBox(tr("Feel"), this);
	auto *feelLay = new QGridLayout(feelBox);
	feelLay->addWidget(new QLabel(tr("Dead zone"), feelBox), 0, 0);
	deadzone_ = new QSlider(Qt::Horizontal, feelBox);
	deadzone_->setRange(0, 50);
	deadzone_->setValue(cfg.deadzone);
	deadzoneLabel_ = new QLabel(QString("%1%").arg(cfg.deadzone), feelBox);
	feelLay->addWidget(deadzone_, 0, 1);
	feelLay->addWidget(deadzoneLabel_, 0, 2);
	feelLay->addWidget(new QLabel(tr("Pan/tilt method"), feelBox), 5, 0);
	auto *modeCombo = new QComboBox(feelBox);
	modeCombo->addItem(tr("Auto (recommended)"), PtAuto);
	modeCombo->addItem(tr("Relative speed commands"), PtRelative);
	modeCombo->addItem(tr("Absolute positions"), PtAbsolute);
	modeCombo->setCurrentIndex(std::clamp(cfg.ptMode, 0, 2));
	feelLay->addWidget(modeCombo, 5, 1, 1, 2);
	connect(modeCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this, modeCombo](int) {
		if (building_)
			return;
		dock_->config().ptMode = modeCombo->currentData().toInt();
		dock_->configChanged();
	});
	curve_ = new QCheckBox(tr("Fine control near the centre (curved response)"), feelBox);
	curve_->setChecked(cfg.fineCurve);
	slow_ = new QCheckBox(tr("Slow pan/tilt when zoomed in"), feelBox);
	slow_->setChecked(cfg.slowWhenZoomed);
	invCamPan_ = new QCheckBox(tr("Camera pans the wrong way (flip pan)"), feelBox);
	invCamPan_->setChecked(cfg.invertCamPan);
	invCamTilt_ = new QCheckBox(tr("Camera tilts the wrong way (flip tilt)"), feelBox);
	invCamTilt_->setChecked(cfg.invertCamTilt);
	feelLay->addWidget(curve_, 1, 0, 1, 3);
	feelLay->addWidget(slow_, 2, 0, 1, 3);
	feelLay->addWidget(invCamPan_, 3, 0, 1, 3);
	feelLay->addWidget(invCamTilt_, 4, 0, 1, 3);
	root->addWidget(feelBox);
	connect(deadzone_, &QSlider::valueChanged, this, [this](int v) {
		if (building_)
			return;
		dock_->config().deadzone = v;
		deadzoneLabel_->setText(QString("%1%").arg(v));
		dock_->configChanged();
	});
	connect(curve_, &QCheckBox::toggled, this, [this](bool on) {
		if (!building_) {
			dock_->config().fineCurve = on;
			dock_->configChanged();
		}
	});
	connect(slow_, &QCheckBox::toggled, this, [this](bool on) {
		if (!building_) {
			dock_->config().slowWhenZoomed = on;
			dock_->configChanged();
		}
	});
	connect(invCamPan_, &QCheckBox::toggled, this, [this](bool on) {
		if (!building_) {
			dock_->config().invertCamPan = on;
			dock_->configChanged();
		}
	});
	connect(invCamTilt_, &QCheckBox::toggled, this, [this](bool on) {
		if (!building_) {
			dock_->config().invertCamTilt = on;
			dock_->configChanged();
		}
	});

	// --- buttons
	auto *btnBox = new QGroupBox(tr("Buttons (click, then press the joystick button)"), this);
	auto *btnLay = new QGridLayout(btnBox);
	for (int a = 0; a < ActCount; ++a) {
		btnLay->addWidget(new QLabel(tr(kActionNames[a]), btnBox), a, 0);
		assignBtn_[a] = new QPushButton(btnBox);
		btnLay->addWidget(assignBtn_[a], a, 1);
		auto *clr = new QPushButton(QString::fromUtf8("\xC3\x97"), btnBox); // ×
		clr->setFixedWidth(28);
		clr->setToolTip(tr("Unassign"));
		btnLay->addWidget(clr, a, 2);
		connect(assignBtn_[a], &QPushButton::clicked, this, [this, a] {
			assignBtn_[a]->setText(tr("Press a button..."));
			dock_->beginButtonLearn(a);
		});
		connect(clr, &QPushButton::clicked, this, [this, a] {
			dock_->cancelLearn();
			dock_->config().buttons[a] = -1;
			dock_->configChanged();
			updateLabels();
		});
	}
	btnLay->setColumnStretch(1, 1);
	auto *hint = new QLabel(tr("To save a preset from the joystick, hold the Save modifier button and press a "
				   "preset button. You can always right-click a preset button in the dock."),
				btnBox);
	hint->setWordWrap(true);
	btnLay->addWidget(hint, ActCount, 0, 1, 3);
	root->addWidget(btnBox);
	root->addStretch(1);

	auto *bb = new QDialogButtonBox(QDialogButtonBox::Close, this);
	outer->addWidget(bb);
	connect(bb, &QDialogButtonBox::rejected, this, &QDialog::accept);
	connect(bb, &QDialogButtonBox::accepted, this, &QDialog::accept);

	// joystick selection
	connect(rescan, &QPushButton::clicked, this, [this] { dock_->refreshJoysticks(); });
	connect(joyCombo_, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this](int) {
		if (building_)
			return;
		dock_->selectJoystick(joyCombo_->currentData().toInt());
	});
	connect(dock_, &PtzDock::joystickListChanged, this, [this] { rebuildJoyCombo(); });
	connect(dock_, &PtzDock::learnFinished, this, [this] {
		for (int r = 0; r < 3; ++r)
			axisLearn_[r]->setText(tr("Learn"));
		updateLabels();
	});

	auto *timer = new QTimer(this);
	timer->setInterval(50);
	connect(timer, &QTimer::timeout, this, &PtzSettingsDialog::tick);
	timer->start();

	dock_->refreshJoysticks();
	rebuildJoyCombo();
	updateLabels();
	building_ = false;
}

PtzSettingsDialog::~PtzSettingsDialog()
{
	dock_->cancelLearn();
}

void PtzSettingsDialog::rebuildJoyCombo()
{
	const bool prev = building_;
	building_ = true;
	joyCombo_->clear();
	joyCombo_->addItem(tr("(none)"), -1);
	int sel = 0;
	for (const JoyDevice &d : dock_->joysticks()) {
		joyCombo_->addItem(QString("%1 [%2]").arg(QString::fromStdString(d.name)).arg(d.id), d.id);
		if (d.id == dock_->activeJoystickId())
			sel = joyCombo_->count() - 1;
	}
	joyCombo_->setCurrentIndex(sel);
	if (dock_->joysticks().empty())
		joyCombo_->setItemText(0, tr("(no joystick detected, plug it in and press Rescan)"));
	building_ = prev;
}

void PtzSettingsDialog::updateLabels()
{
	Config &cfg = dock_->config();
	for (int a = 0; a < ActCount; ++a)
		assignBtn_[a]->setText(buttonText(cfg.buttons[a]));
	const bool prev = building_;
	building_ = true;
	axisCombo_[0]->setCurrentIndex(cfg.panAxis);
	axisCombo_[1]->setCurrentIndex(cfg.tiltAxis);
	axisCombo_[2]->setCurrentIndex(cfg.zoomAxis);
	building_ = prev;
}

void PtzSettingsDialog::tick()
{
	const JoyState &s = dock_->joyState();
	for (int i = 0; i < 6; ++i) {
		axisBars_[i]->setEnabled(s.ok && s.hasAxis[i]);
		axisBars_[i]->setValue(s.ok ? static_cast<int>((s.axis[i] + 1.0f) * 100.0f) : 100);
	}
	QString held;
	for (int b = 0; b < 32; ++b)
		if ((s.buttons >> b) & 1u)
			held += QString(" %1").arg(b + 1);
	buttonsLabel_->setText(tr("Buttons held:%1").arg(held.isEmpty() ? tr(" none") : held));
}
