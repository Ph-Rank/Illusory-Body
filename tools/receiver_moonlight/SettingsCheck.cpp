// SPDX-License-Identifier: GPL-3.0-only
#include "settings/streamingpreferences.h"

#include <QAccessible>
#include <QDir>
#include <QGuiApplication>
#include <QQmlEngine>
#include <QQuickItem>
#include <QQuickView>
#include <QSettings>
#include <QTemporaryDir>
#include <QTest>

#include <cstdio>
#include <stdexcept>

// These calls are the only native environment dependencies of the actual
// StreamingPreferences implementation. The rest of the view is real QML.
namespace WMUtils {
bool isRunningWayland() { return false; }
bool isGpuSlow() { return false; }
}

namespace {

class DisplayProperties : public QObject {
	Q_OBJECT
	Q_PROPERTY(bool hasVulkanRenderer MEMBER hasVulkanRenderer CONSTANT)
	Q_PROPERTY(bool hasDesktopEnvironment MEMBER hasDesktopEnvironment CONSTANT)
	Q_PROPERTY(bool hasDiscordIntegration MEMBER hasDiscordIntegration CONSTANT)
	Q_PROPERTY(bool isDarwin MEMBER isDarwin CONSTANT)
	Q_PROPERTY(bool supportsHdr MEMBER supportsHdr CONSTANT)
	Q_PROPERTY(bool rendererAlwaysFullScreen MEMBER rendererAlwaysFullScreen CONSTANT)
	Q_PROPERTY(bool usesMaterial3Theme MEMBER usesMaterial3Theme CONSTANT)
	Q_PROPERTY(QSize maximumResolution MEMBER maximumResolution CONSTANT)

public:
	bool hasVulkanRenderer = true;
	bool hasDesktopEnvironment = true;
	bool hasDiscordIntegration = false;
	bool isDarwin = false;
	bool supportsHdr = false;
	bool rendererAlwaysFullScreen = false;
	bool usesMaterial3Theme = false;
	QSize maximumResolution{ 1920, 1080 };

	Q_INVOKABLE void refreshDisplays() {}
	Q_INVOKABLE QRect getNativeResolution(int displayIndex) {
		return displayIndex == 0 ? QRect(0, 0, 1920, 1080) : QRect();
	}
	Q_INVOKABLE QRect getSafeAreaResolution(int displayIndex) { return getNativeResolution(displayIndex); }
	Q_INVOKABLE int getRefreshRate(int displayIndex) { return displayIndex == 0 ? 60 : 0; }
};

class IdleServices : public QObject {
	Q_OBJECT

public:
	Q_INVOKABLE void setUiNavMode(bool) {}
	Q_INVOKABLE int getConnectedGamepads() { return 0; }
	Q_INVOKABLE void stopPollingAsync() {}
	Q_INVOKABLE void startPolling() {}
};

void Check(bool condition, const char* message) {
	if (!condition) {
		throw std::runtime_error(message);
	}
}

bool ReadSavedChoice(const char* key = "receiverlanczos") {
	QSettings settings;
	settings.sync();
	Check(settings.status() == QSettings::NoError, "could not read portable INI");
	return settings.value(key, false).toBool();
}

void Run(const QString& sourceDir, const QString& testDir) {
	QDir dir(testDir);
	Check(dir.exists(), "portable test directory does not exist");
	QTemporaryDir profile(dir.filePath("settings-profile-XXXXXX"));
	Check(profile.isValid(), "could not create a temporary E-drive profile");
	QSettings::setDefaultFormat(QSettings::IniFormat);
	QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, profile.path());
	QSettings::setPath(QSettings::IniFormat, QSettings::SystemScope, profile.path());

	// Register only inert versions of services outside the real settings view.
	DisplayProperties displays;
	IdleServices computerManager;
	IdleServices gamepads;
	qmlRegisterSingletonInstance("SystemProperties", 1, 0, "SystemProperties", &displays);
	qmlRegisterSingletonInstance("ComputerManager", 1, 0, "ComputerManager", &computerManager);
	qmlRegisterSingletonInstance("SdlGamepadKeyNavigation", 1, 0, "SdlGamepadKeyNavigation", &gamepads);
	qmlRegisterSingletonType<StreamingPreferences>("StreamingPreferences", 1, 0, "StreamingPreferences",
		[](QQmlEngine* engine, QJSEngine*) -> QObject* {
			auto* prefs = StreamingPreferences::get(engine);
			QQmlEngine::setObjectOwnership(prefs, QQmlEngine::CppOwnership);
			return prefs;
		});

	auto* prefs = StreamingPreferences::get();
	Check(!prefs->receiverLanczos && !ReadSavedChoice(), "fresh profile must default to off");
#ifdef VN_ARTCNN_SETTINGS_CHECK
	Check(!prefs->receiverArtCnn && !ReadSavedChoice("receiverartcnn"), "fresh profile must default to standard scaling");
	{
		QSettings legacy;
		legacy.setValue("receiverlanczos", true);
		legacy.sync();
		prefs->reload();
	}
#endif
	QQuickView view;
	view.setResizeMode(QQuickView::SizeRootObjectToView);
	view.resize(1200, 900);
	view.setSource(QUrl::fromLocalFile(QDir(sourceDir).filePath("app/gui/SettingsView.qml")));
	Check(view.status() == QQuickView::Ready && view.rootObject(), "actual SettingsView QML failed to load");
	view.show();
	QCoreApplication::processEvents();
#ifdef VN_ARTCNN_SETTINGS_CHECK
	auto* option = view.rootObject()->findChild<QQuickItem*>("receiverUpscaleChoice");
	Check(option && option->isVisible() && option->isEnabled(), "Vulkan mode control missing from SettingsView");
	Check(option->activeFocusOnTab() && option->property("currentIndex").toInt() == 1,
		"mode is unreachable or did not migrate the old Lanczos choice");
	option->forceActiveFocus(Qt::TabFocusReason);
	Check(option->hasActiveFocus(), "keyboard focus was rejected");
	auto* accessible = QAccessible::queryAccessibleInterface(option);
	Check(accessible && accessible->role() == QAccessible::ComboBox &&
		accessible->text(QAccessible::Name).contains("upscaling") && accessible->text(QAccessible::Description).contains("Vulkan"),
		"accessible mode role, name or description missing");
	QTest::keyClick(&view, Qt::Key_Space);
	QTest::keyClick(&view, Qt::Key_Down);
	QTest::keyClick(&view, Qt::Key_Return);
	Check(option->property("currentIndex").toInt() == 2 && prefs->receiverArtCnn && prefs->receiverLanczos,
		"keyboard did not select ArtCNN");
	prefs->save();
	Check(ReadSavedChoice() && ReadSavedChoice("receiverartcnn"), "ArtCNN did not persist with its Lanczos fallback");
	prefs->receiverLanczos = prefs->receiverArtCnn = false;
	prefs->reload();
	Check(prefs->receiverArtCnn && prefs->receiverLanczos, "ArtCNN could not be read from the portable INI");
	option->forceActiveFocus(Qt::TabFocusReason);
	QTest::keyClick(&view, Qt::Key_Space);
	QTest::keyClick(&view, Qt::Key_Home);
	QTest::keyClick(&view, Qt::Key_Return);
	Check(option->property("currentIndex").toInt() == 0 && !prefs->receiverArtCnn && !prefs->receiverLanczos,
		"keyboard did not restore standard scaling");
	prefs->save();
	Check(!ReadSavedChoice() && !ReadSavedChoice("receiverartcnn"), "standard scaling did not persist");
	std::puts(R"json({"status":"pass","checked_actual_source_qml":true,"default_standard":true,"legacy_lanczos_migrated":true,"keyboard_artcnn_and_standard":true,"accessible_mode":true,"portable_ini_round_trip":true})json");
#else
	auto* option = view.rootObject()->findChild<QQuickItem*>("receiverLanczosCheck");
	Check(option && option->isVisible() && option->isEnabled(), "Vulkan option missing from SettingsView");
	Check(option->activeFocusOnTab() && !option->property("checked").toBool(), "option is not keyboard reachable or default off");
	option->forceActiveFocus(Qt::TabFocusReason);
	Check(option->hasActiveFocus(), "keyboard focus was rejected");

	auto* accessible = QAccessible::queryAccessibleInterface(option);
	Check(accessible && accessible->role() == QAccessible::CheckBox, "accessible checkbox role missing");
	Check(accessible->text(QAccessible::Name).contains("Lanczos") &&
		  accessible->text(QAccessible::Description).contains("Vulkan"), "accessible name or format guidance missing");
	QTest::keyClick(&view, Qt::Key_Space);
	Check(option->property("checked").toBool() && prefs->receiverLanczos, "space did not enable the setting");
	prefs->save();
	Check(ReadSavedChoice(), "enabled setting did not persist to portable INI");
	prefs->receiverLanczos = false;
	prefs->reload();
	Check(prefs->receiverLanczos, "enabled setting did not reload from portable INI");

	QTest::keyClick(&view, Qt::Key_Space);
	Check(!option->property("checked").toBool() && !prefs->receiverLanczos, "space did not disable the setting");
	prefs->save();
	Check(!ReadSavedChoice(), "disabled setting did not persist to portable INI");
	std::puts(R"json({"status":"pass","packaged_settings_qml":false,"checked_actual_source_qml":true,"default_off":true,"keyboard_space_on_off":true,"accessible_checkbox_name_description":true,"portable_ini_round_trip":true,"network_services_started":false})json");
#endif
}

}

int main(int argc, char* argv[]) {
	qputenv("QT_QPA_PLATFORM", "offscreen");
	qputenv("QT_QUICK_BACKEND", "software");
	QGuiApplication app(argc, argv);
	QCoreApplication::setOrganizationName("VN Upscaler Settings Test");
	QCoreApplication::setApplicationName("Moonlight Portable Settings Probe");
	const auto args = app.arguments();
	try {
		Check(args.size() == 3 && args[1].startsWith("E:/", Qt::CaseInsensitive) &&
			  args[2].startsWith("E:/", Qt::CaseInsensitive), "usage: SettingsCheck <E:/Moonlight-source> <E:/test-directory>");
		Run(args[1], args[2]);
		return 0;
	} catch (const std::exception& error) {
		std::fprintf(stderr, "FAIL: %s\n", error.what());
		return 1;
	}
}

#include "SettingsCheck.moc"
