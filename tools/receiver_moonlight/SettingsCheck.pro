TEMPLATE = app
TARGET = SettingsCheck
QT += quick quickcontrols2 testlib
CONFIG += c++17 console
CONFIG -= app_bundle
contains(CONFIG, artcnn_settings): DEFINES += VN_ARTCNN_SETTINGS_CHECK

isEmpty(MOONLIGHT_SOURCE): error(Set MOONLIGHT_SOURCE to the separate checkout with both receiver patches applied)
INCLUDEPATH += $$MOONLIGHT_SOURCE/app
SOURCES += SettingsCheck.cpp $$MOONLIGHT_SOURCE/app/settings/streamingpreferences.cpp
HEADERS += $$MOONLIGHT_SOURCE/app/settings/streamingpreferences.h
