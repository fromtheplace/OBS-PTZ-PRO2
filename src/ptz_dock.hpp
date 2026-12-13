#pragma once

#include <QDialog>
#include <QWidget>

#include <array>
#include <memory>
#include <vector>

#include "joystick.hpp"
#include "ptz_camera.hpp"
#include "ptz_config.hpp"

class QCheckBox;
class QComboBox;
class QLabel;
class QProgressBar;
class QPushButton;
class QSlider;
class QTimer;

class PtzDock : public QWidget {
	Q_OBJECT

public:
	explicit PtzDock(QWidget *parent = nullptr);
	~PtzDock() override;

	Config &config() { return cfg_; }
	const JoyState &joyState() const { return joy_; }
	const std::vector<JoyDevice> &joysticks() const { return joyDevices_; }
	int activeJoystickId() const { return reader_.isOpen() ? reader_.id() : -1; }

	void refreshJoysticks(bool force = true);
	void selectJoystick(int id); // -1 = none
	void configChanged();        // call after editing config(): applies + saves

	void beginButtonLearn(int action);
	void beginAxisLearn(int which); // 0 pan, 1 tilt, 2 zoom
	void cancelLearn();

signals:
	void learnFinished();
	void joystickListChanged();

private slots:
	void poll();
	void slowTick();
	void onConnectClicked();
	void refreshCameras();
	void autoConnect();
	void openSettings();

private:
	void buildUi();
	void connectCamera();
	void disconnectCamera();
	void applyVelocity();
	void processJoystick(const JoyState &s);
	void recallPreset(int i);
	void savePreset(int i);
	void clearPreset(int i);
	void refreshPresetButtons();
	void setStatus(const QString &text);
	float shape(float a, bool invert) const;

	Config cfg_;
	std::unique_ptr<PtzCamera> camera_;
	joystick::Reader reader_;
	std::vector<JoyDevice> joyDevices_;
	JoyState joy_;
	uint32_t prevButtons_ = 0;

	// held velocities from on-screen buttons and from the joystick
	float uiPan_ = 0, uiTilt_ = 0, uiZoom_ = 0, uiFocus_ = 0;
	float joyPan_ = 0, joyTilt_ = 0, joyZoom_ = 0, joyFocus_ = 0;
	float lastSent_[4] = {1e9f, 1e9f, 1e9f, 1e9f};

	int learnButton_ = -1;
	int learnAxis_ = -1;
	float axisBaseline_[6] = {0, 0, 0, 0, 0, 0};
	bool wasConnected_ = false;
	int slowCount_ = 0;

	QComboBox *cameraCombo_ = nullptr;
	QPushButton *refreshBtn_ = nullptr;
	QPushButton *connectBtn_ = nullptr;
	QPushButton *afBtn_ = nullptr;
	QSlider *focusSlider_ = nullptr;
	QLabel *focusLabel_ = nullptr;
	QSlider *speedSlider_ = nullptr;
	QLabel *speedLabel_ = nullptr;
	QLabel *statusLabel_ = nullptr;
	std::array<QPushButton *, kPresetCount> presetBtns_{};
	QTimer *pollTimer_ = nullptr;
	QTimer *slowTimer_ = nullptr;
};

class PtzSettingsDialog : public QDialog {
	Q_OBJECT

public:
	PtzSettingsDialog(PtzDock *dock, QWidget *parent);
	~PtzSettingsDialog() override;

private slots:
	void tick();
	void updateLabels();

private:
	void rebuildJoyCombo();

	PtzDock *dock_;
	QComboBox *joyCombo_ = nullptr;
	QProgressBar *axisBars_[6] = {};
	QLabel *buttonsLabel_ = nullptr;
	QComboBox *axisCombo_[3] = {};
	QCheckBox *axisInv_[3] = {};
	QPushButton *axisLearn_[3] = {};
	QSlider *deadzone_ = nullptr;
	QLabel *deadzoneLabel_ = nullptr;
	QCheckBox *curve_ = nullptr;
	QCheckBox *invCamPan_ = nullptr;
	QCheckBox *invCamTilt_ = nullptr;
	QCheckBox *slow_ = nullptr;
	QPushButton *assignBtn_[ActCount] = {};
	bool building_ = true;
};
