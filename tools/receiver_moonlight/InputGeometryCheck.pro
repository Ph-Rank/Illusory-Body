TEMPLATE = app
TARGET = InputGeometryCheck
QT += core qml network
CONFIG += c++17 console
CONFIG -= app_bundle
DEFINES += SDL_MAIN_HANDLED

isEmpty(MOONLIGHT_SOURCE): error(Set MOONLIGHT_SOURCE to the pinned Moonlight checkout with extracted Windows dependencies)
isEmpty(MOONLIGHT_DEPS): MOONLIGHT_DEPS = $$MOONLIGHT_SOURCE
INCLUDEPATH += $$MOONLIGHT_SOURCE/app \
    $$MOONLIGHT_DEPS/libs/windows/include/x64/SDL2 \
    $$MOONLIGHT_DEPS/moonlight-common-c/moonlight-common-c/src \
    $$MOONLIGHT_DEPS/qmdnsengine \
    $$MOONLIGHT_DEPS/qmdnsengine/qmdnsengine/src/include
LIBS += -L$$MOONLIGHT_DEPS/libs/windows/lib/x64 -lSDL2
SOURCES += InputGeometryCheck.cpp \
    $$MOONLIGHT_SOURCE/app/settings/streamingpreferences.cpp \
    $$MOONLIGHT_SOURCE/app/streaming/streamutils.cpp
contains(CONFIG, simulated_mouse_buttons) {
    DEFINES += INPUT_GEOMETRY_SIMULATED_BUTTONS
    SOURCES += InputGeometryMouseHarness.cpp
} else {
    SOURCES += $$MOONLIGHT_SOURCE/app/streaming/input/mouse.cpp
}
contains(CONFIG, dynamic_mouse_viewport) {
    DEFINES += INPUT_GEOMETRY_DYNAMIC_VIEWPORT
}
HEADERS += $$MOONLIGHT_SOURCE/app/settings/streamingpreferences.h
