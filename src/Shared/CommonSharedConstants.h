#pragma once

namespace Magpie {

struct CommonSharedConstants {
	static constexpr const wchar_t* SINGLE_INSTANCE_MUTEX_NAME = L"{7128CDC8-4E37-4DC3-8EB7-C37BD2F72869}";
	static constexpr const wchar_t* TOUCH_HELPER_SINGLE_INSTANCE_MUTEX_NAME = L"{0F34C354-44E5-48E3-971D-F5E5B59B5C90}";

	static constexpr const wchar_t* MAIN_WINDOW_CLASS_NAME = L"VN_Upscaler_Main";
	static constexpr const wchar_t* TITLE_BAR_WINDOW_CLASS_NAME = L"VN_Upscaler_TitleBar";
	static constexpr const wchar_t* NOTIFY_ICON_WINDOW_CLASS_NAME = L"VN_Upscaler_NotifyIcon";
	static constexpr const wchar_t* HOTKEY_WINDOW_CLASS_NAME = L"VN_Upscaler_Hotkey";
	static constexpr const wchar_t* SCALING_WINDOW_CLASS_NAME = L"VN_Upscaler_Scaling";
	static constexpr const wchar_t* RENDERER_CHILD_WINDOW_CLASS_NAME = L"VN_Upscaler_Renderer";
	static constexpr const wchar_t* SCALING_BORDER_HELPER_WINDOW_CLASS_NAME = L"VN_Upscaler_ScalingBorderHelper";
	static constexpr const wchar_t* DDF_WINDOW_CLASS_NAME = L"VN_Upscaler_DDF";
	static constexpr const wchar_t* TOUCH_HELPER_WINDOW_CLASS_NAME = L"VN_Upscaler_TouchHelper";
	static constexpr const wchar_t* TOUCH_HELPER_HOLE_WINDOW_CLASS_NAME = L"VN_Upscaler_TouchHelperHole";
	static constexpr const wchar_t* TOAST_WINDOW_CLASS_NAME = L"VN_Upscaler_Toast";

	static constexpr const wchar_t* LOGS_DIR = L"logs";
	static constexpr const wchar_t* LOG_PATH = L"logs\\magpie.log";
	static constexpr const wchar_t* REGISTER_TOUCH_HELPER_LOG_PATH = L"logs\\register_touch_helper.log";
	static constexpr const wchar_t* TOUCH_HELPER_LOG_NAME = L"magpie_touch_helper.log";
	static constexpr const wchar_t* UPDATER_LOG_NAME = L"magpie_updater.log";

	static constexpr const wchar_t* CONFIG_DIR = L"config";
	static constexpr const wchar_t* CONFIG_FILENAME = L"config.json";
	static constexpr const wchar_t* SOURCES_DIR = L"sources";
	static constexpr const wchar_t* EFFECTS_DIR = L"effects";
	static constexpr const wchar_t* CACHE_DIR = L"cache";
	static constexpr const wchar_t* UPDATE_DIR = L"update";

	static constexpr const wchar_t* OPTION_LAUNCH_WITHOUT_WINDOW = L"-t";

	static constexpr UINT WM_NOTIFY_ICON = WM_USER;
	static constexpr UINT WM_FRONTEND_RENDER = WM_USER + 1;

	static constexpr const wchar_t* WM_MAGPIE_SHOWME = L"WM_VN_UPSCALER_SHOWME";
	static constexpr const wchar_t* WM_MAGPIE_QUIT = L"WM_VN_UPSCALER_QUIT";
	static constexpr const wchar_t* WM_MAGPIE_SCALINGCHANGED = L"VnUpscalerScalingChanged";
	static constexpr const wchar_t* WM_MAGPIE_TOUCHHELPER = L"VnUpscalerTouchHelper";

	static constexpr int MAX_LOG_SIZE = 500000;
};

}
