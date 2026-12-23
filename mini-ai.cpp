#include <Windows.h>
#include <commdlg.h> // Common Dialogs for Load/Save

#include <dxgi1_4.h>
#include <d3d11.h>
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "d3d11.lib")

#include <dwmapi.h> // DwmSetWindowAttribute
#pragma comment(lib, "dwmapi.lib")

#include <uxtheme.h>
#pragma comment(lib, "uxtheme.lib")
#pragma comment(linker,"\"/manifestdependency:type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")

#include <commctrl.h>
#pragma comment(lib, "comctl32.lib")

#include <winhttp.h>
#pragma comment(lib, "winhttp.lib")

#include <wrl/client.h>
#include <wincodec.h>
#pragma comment(lib, "windowscodecs.lib")

#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <mfmediaengine.h>
#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfreadwrite.lib")
#pragma comment(lib, "mfuuid.lib")
#pragma comment(lib, "oleaut32.lib")

#include <thread>
#include <string>
#include <string_view>
#include <cwctype>
#include <cstring>
#include <fstream>
#include <atomic>
#include <filesystem>
#include <sstream>
#include <iomanip>
#include <iostream>
#include <vector>
#include <algorithm>
#include <deque>
#include <memory>
#include <mutex>
#include <cmath>
#include <csignal>

#define STB_IMAGE_IMPLEMENTATION
#define STBI_WINDOWS_UTF8
#include "lib/stb/stb_image.h"

#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "lib/stb/stb_image_write.h"

#define STB_IMAGE_RESIZE_IMPLEMENTATION
#include "lib/stb/stb_image_resize2.h"

#include "lib/stable-diffusion/stable-diffusion.h"

#pragma warning(push)
#pragma warning(disable: 4267)
#pragma warning(disable: 4305)
#include "lib/llama/llama.h"
#include "lib/llama/mtmd.h"
#include "lib/llama/mtmd-image.h"
#include "lib/llama/mtmd-helper.h"
#pragma warning(pop)

#define LINK_DLL_FUNCTION(name, dll) using PFN_##name = decltype(&name); PFN_##name name = (PFN_##name)GetProcAddress(dll, #name); assert(name);

// Unique button IDs
#define IDC_LOAD_BUTTON 100
#define IDC_SAVE_BUTTON 101
#define IDC_GENERATE_BUTTON 102
#define IDC_COPY_BUTTON 103
#define IDC_CLEAR_BUTTON 104
#define IDC_UNDO_BUTTON 105
#define IDC_REDO_BUTTON 106
#define IDC_VIDEO_FPS_COMBO 107
#define IDC_VIDEO_SECONDS_COMBO 108

// Shortcut Command IDs
#define ID_ACCEL_LOAD     201
#define ID_ACCEL_SAVE     202
#define ID_ACCEL_GENERATE 204

#define IDI_APPICON 101
#define IDT_ANIM 1001          // timer for lightweight generation activity animation
#define IDT_MEM  1002          // timer for RAM/VRAM title bar refresh

static wchar_t originalWorkingDir[MAX_PATH] = {}; // at application start the working directory is remembered and all file operations will be done based on that
static wchar_t promptPath[MAX_PATH] = {}; // the absolute path of prompt.txt
static int w = 512, h = 512, c = 3; // properties of the current image
static unsigned char* rgba = nullptr; // byte data of current image
static unsigned char* rgba2 = nullptr; // byte data of current image's scaled version (aspect-preserved fit)
static size_t rgba2_cap = 0; // allocated byte capacity of rgba2
static int w2 = 512, h2 = 512; // size of the image display area (from window client) — also the generation resolution
static int disp_w = 0, disp_h = 0; // actual size of the scaled display image (aspect preserved, maximized)
static int batch_count = 1;// number of images to generate
static int video_fps = 24; // video generation frames per second
static int video_seconds = 2; // video generation total seconds
static int text_height = 180; // textbox input height
static const int button_height = 45; // height of all the buttons on the bottom row
static const int splitter_thickness = 8; // image/textbox separator thickness
static const int reference_image_area_height = 120; // fixed height area for reference images
static bool is_dragging = false; // separator dragging
// UI-only transform relative to the fitted image. Never resize the generation input.
struct CanvasView
{
	double zoom = 1.0, x = 0, y = 0;

	void zoom_at(POINT pt, int delta)
	{
		const double next = std::clamp(zoom * std::pow(1.2, double(delta) / WHEEL_DELTA), 1.0 / 32, 64.0);
		const double ratio = next / zoom;
		x += (pt.x + 0.5 - w2 * 0.5 - x) * (1 - ratio);
		y += (pt.y + 0.5 - h2 * 0.5 - y) * (1 - ratio);
		zoom = next;
	}
};
static CanvasView canvas;
static std::atomic<bool> reset_canvas_on_paint{ false };

static bool offload_to_cpu = false; // keep parameters offloaded to CPU (can help with out of memory)
static bool is_text_encode_cpu = false; // cpu or gpu execution preference for text encode phase (can help with out of memory)
static bool is_cpu = false; // cpu or gpu execution preference
static bool resize_fixed = false; // fix for WM_SIZE overriding a resize operation
static std::atomic_bool is_generating{ false }; // true when background thread is running generation task
static std::atomic_bool cancel_request{ false }; // true when user pushed STOP button and background generation task should be cancelled before it finishes
static std::string progress_errors; // errors while generation is running are collected here but not presented to user yet
static std::string final_errors; // if generation fails then the errors wil be copied here and shown to user
static CRITICAL_SECTION log_cs;
static bool log_cs_inited = false;
static bool tiling_enabled = false;

void append_error_log(const char* text)
{
	if (!text || !text[0] || !originalWorkingDir[0])
		return;
	if (log_cs_inited) EnterCriticalSection(&log_cs);
	wchar_t log_path[MAX_PATH] = {};
	_snwprintf(log_path, MAX_PATH, L"%s/log.txt", originalWorkingDir);
	FILE* f = _wfopen(log_path, L"ab");
	if (f)
	{
		time_t t = std::time(nullptr);
		struct tm time_info = {};
		localtime_s(&time_info, &t);
		char ts[32] = {};
		snprintf(ts, sizeof(ts), "[%04d-%02d-%02d %02d:%02d:%02d] ",
			time_info.tm_year + 1900, time_info.tm_mon + 1, time_info.tm_mday,
			time_info.tm_hour, time_info.tm_min, time_info.tm_sec);
		fwrite(ts, 1, strlen(ts), f);
		size_t len = strlen(text);
		fwrite(text, 1, len, f);
		if (len == 0 || text[len - 1] != '\n')
			fwrite("\n", 1, 1, f);
		fflush(f);
		fclose(f);
	}
	if (log_cs_inited) LeaveCriticalSection(&log_cs);
}

static LONG WINAPI crash_exception_handler(EXCEPTION_POINTERS* ep)
{
	char buf[256] = {};
	DWORD code = (ep && ep->ExceptionRecord) ? ep->ExceptionRecord->ExceptionCode : 0;
	void* addr = (ep && ep->ExceptionRecord) ? ep->ExceptionRecord->ExceptionAddress : nullptr;
	snprintf(buf, sizeof(buf), "CRASH: Unhandled exception 0x%08lX at %p", code, addr);
	append_error_log(buf);
	return EXCEPTION_CONTINUE_SEARCH;
}

static void crash_abort_handler(int sig)
{
	char buf[128] = {};
	snprintf(buf, sizeof(buf), "CRASH: Process abort (signal %d)", sig);
	append_error_log(buf);
}
static std::string thinking_text; // thinking text output if model has one
static CRITICAL_SECTION image_cs; // protects rgba / rgba2 / w,h,disp_* between UI and generation threads
static HWND window = nullptr;
static HWND hEdit = nullptr;
static HWND hBtnLoad = nullptr;
static HWND hBtnSave = nullptr;
static HWND hBtnCopy = nullptr;
static HWND hBtnClear = nullptr;
static HWND hBtnGenerate = nullptr;
static HWND hBtnUndo = nullptr;
static HWND hBtnRedo = nullptr;
static HWND hLblVideoFps = nullptr;
static HWND hCmbVideoFps = nullptr;
static HWND hLblVideoSeconds = nullptr;
static HWND hCmbVideoSeconds = nullptr;
static HFONT hSettingsFont = nullptr;
static const int settings_bar_height = 42; // height of the video settings bar (only visible in video mode)
static const int video_fps_min = 1, video_fps_max = 120;
static const int video_seconds_min = 1, video_seconds_max = 60;
static const int video_fps_presets[] = { 8, 12, 16, 24, 30, 60 };
static const int video_seconds_presets[] = { 2, 4, 8, 10, 15, 20 };

enum class MODE
{
	IMAGE_GENERATE,
	IMAGE_EDIT,
	ASK,
	VIDEO,
};
static MODE mode = MODE::IMAGE_GENERATE;
static int preview_interval = 2;
static constexpr struct {
	int interval;
	const wchar_t* label;
} preview_choices[] = {
	{ 0, L"Disabled" }, { 1, L"Every step" }, { 2, L"Every 2 steps" },
	{ 5, L"Every 5 steps" }, { 10, L"Every 10 steps" }
};

// Values are persisted in the registry. Leave retired model IDs unused.
enum class IMAGE_MODEL
{
	Z_IMAGE_TURBO = 0,
	FLUX2_KLEIN_9B = 2,
	QWEN_IMAGE_2_1 = 5,
	FLUX3_KLEIN = 7,
	MOSS_IMAGE = 8,
};
static IMAGE_MODEL image_model = IMAGE_MODEL::Z_IMAGE_TURBO;

enum class EDIT_MODEL
{
	FLUX2_KLEIN_9B = 0,
	QWEN_IMAGE_2_1 = 2,
	FLUX3_KLEIN = 3,
	MOSS_IMAGE = 4,
};
static EDIT_MODEL edit_model = EDIT_MODEL::FLUX2_KLEIN_9B;

enum class TEXT_MODEL
{
	QWEN_3_8 = 1, // Keep saved TextModel IDs stable.
	GEMMA_4 = 2,
	QWEN_3_VL = 3,
};
static TEXT_MODEL text_model = TEXT_MODEL::QWEN_3_8;

// Values are persisted in the registry. Leave retired model IDs unused.
enum class VIDEO_MODEL
{
	LTX_2_5 = 1,
	MINIMAX_H3 = 2,
};
static VIDEO_MODEL video_model = VIDEO_MODEL::MINIMAX_H3;

struct GpuDevice
{
	std::string name;     // ggml backend device name, e.g. "Vulkan0"
	std::wstring display; // UI label, e.g. L"Vulkan0 — AMD Radeon RX 6650 XT"
};
static std::vector<GpuDevice> gpu_devices;
static bool gpu_devices_enumerated = false;
static std::string selected_gpu_device; // empty = Auto

static bool is_cuda_device_name(const char* name)
{
	return name && _strnicmp(name, "CUDA", 4) == 0;
}

static FARPROC get_ggml_proc(HMODULE ggml, HMODULE ggml_base, const char* name)
{
	FARPROC p = ggml ? GetProcAddress(ggml, name) : nullptr;
	if (!p && ggml_base) p = GetProcAddress(ggml_base, name);
	return p;
}

static ggml_backend_dev_t select_best_ggml_gpu_device(HMODULE ggml, const std::string& preferred_name, std::string* out_name = nullptr)
{
	if (out_name) out_name->clear();
	if (!ggml) return nullptr;
	HMODULE ggml_base = GetModuleHandleW(L"ggml-base.dll");

	using PFN_ggml_backend_dev_count = decltype(&ggml_backend_dev_count);
	using PFN_ggml_backend_dev_get = decltype(&ggml_backend_dev_get);
	using PFN_ggml_backend_dev_by_name = decltype(&ggml_backend_dev_by_name);
	using PFN_ggml_backend_dev_name = decltype(&ggml_backend_dev_name);
	using PFN_ggml_backend_dev_type = decltype(&ggml_backend_dev_type);
	using PFN_ggml_backend_dev_memory = decltype(&ggml_backend_dev_memory);

	auto fn_count = (PFN_ggml_backend_dev_count)get_ggml_proc(ggml, ggml_base, "ggml_backend_dev_count");
	auto fn_get = (PFN_ggml_backend_dev_get)get_ggml_proc(ggml, ggml_base, "ggml_backend_dev_get");
	auto fn_by_name = (PFN_ggml_backend_dev_by_name)get_ggml_proc(ggml, ggml_base, "ggml_backend_dev_by_name");
	auto fn_name = (PFN_ggml_backend_dev_name)get_ggml_proc(ggml, ggml_base, "ggml_backend_dev_name");
	auto fn_type = (PFN_ggml_backend_dev_type)get_ggml_proc(ggml, ggml_base, "ggml_backend_dev_type");
	auto fn_memory = (PFN_ggml_backend_dev_memory)get_ggml_proc(ggml, ggml_base, "ggml_backend_dev_memory");

	if (!preferred_name.empty() && fn_by_name)
	{
		ggml_backend_dev_t dev = fn_by_name(preferred_name.c_str());
		if (dev)
		{
			if (out_name) *out_name = preferred_name;
			return dev;
		}
	}

	if (!fn_count || !fn_get || !fn_name || !fn_type)
		return nullptr;

	// Prefer discrete GPUs (excluding iGPUs), choosing the device with the most free VRAM
	// and preferring CUDA over Vulkan when free memory is comparable (e.g. same GPU).
	constexpr size_t cuda_free_margin = 256ull * 1024ull * 1024ull;
	auto pick_for_type = [&](enum ggml_backend_dev_type wanted_type) -> ggml_backend_dev_t {
		ggml_backend_dev_t best = nullptr;
		size_t best_free = 0;
		size_t best_total = 0;
		bool best_cuda = false;

		const size_t n = fn_count();
		for (size_t i = 0; i < n; ++i)
		{
			ggml_backend_dev_t dev = fn_get(i);
			if (!dev || fn_type(dev) != wanted_type)
				continue;
			const char* name = fn_name(dev);
			if (!name || !name[0])
				continue;

			size_t free_mem = 0, total_mem = 0;
			if (fn_memory)
				fn_memory(dev, &free_mem, &total_mem);
			const bool is_cuda = is_cuda_device_name(name);

			bool better = !best;
			if (!better)
			{
				if (is_cuda != best_cuda)
				{
					if (is_cuda)
						better = (free_mem + cuda_free_margin >= best_free);
					else
						better = (free_mem > best_free + cuda_free_margin);
				}
				else if (free_mem != best_free)
				{
					better = free_mem > best_free;
				}
				else
				{
					better = total_mem > best_total;
				}
			}

			if (better)
			{
				best = dev;
				best_free = free_mem;
				best_total = total_mem;
				best_cuda = is_cuda;
			}
		}
		return best;
	};

	ggml_backend_dev_t chosen = pick_for_type(GGML_BACKEND_DEVICE_TYPE_GPU);
	if (!chosen)
		chosen = pick_for_type(GGML_BACKEND_DEVICE_TYPE_IGPU);
	if (chosen && out_name)
	{
		const char* name = fn_name(chosen);
		if (name) *out_name = name;
	}
	return chosen;
}

void enumerate_gpu_devices()
{
	if (gpu_devices_enumerated || is_generating.load())
		return;
	gpu_devices_enumerated = true;
	gpu_devices.clear();

	wchar_t dll_dir[MAX_PATH] = {};
	_snwprintf(dll_dir, MAX_PATH, L"%s/lib/stable-diffusion", originalWorkingDir);
	SetDllDirectory(dll_dir);

	HMODULE ggml = LoadLibrary(L"ggml.dll");
	if (ggml)
	{
		using PFN_ggml_backend_load_all_from_path = decltype(&ggml_backend_load_all_from_path);
		using PFN_ggml_backend_reg_count = decltype(&ggml_backend_reg_count);
		using PFN_ggml_backend_reg_get = decltype(&ggml_backend_reg_get);
		using PFN_ggml_backend_unload = decltype(&ggml_backend_unload);
		using PFN_ggml_backend_dev_count = decltype(&ggml_backend_dev_count);
		using PFN_ggml_backend_dev_get = decltype(&ggml_backend_dev_get);
		using PFN_ggml_backend_dev_name = decltype(&ggml_backend_dev_name);
		using PFN_ggml_backend_dev_description = decltype(&ggml_backend_dev_description);
		using PFN_ggml_backend_dev_type = decltype(&ggml_backend_dev_type);

		HMODULE ggml_base = GetModuleHandleW(L"ggml-base.dll");
		auto fn_load_all = (PFN_ggml_backend_load_all_from_path)get_ggml_proc(ggml, ggml_base, "ggml_backend_load_all_from_path");
		auto fn_reg_count = (PFN_ggml_backend_reg_count)get_ggml_proc(ggml, ggml_base, "ggml_backend_reg_count");
		auto fn_reg_get = (PFN_ggml_backend_reg_get)get_ggml_proc(ggml, ggml_base, "ggml_backend_reg_get");
		auto fn_unload = (PFN_ggml_backend_unload)get_ggml_proc(ggml, ggml_base, "ggml_backend_unload");
		auto fn_dev_count = (PFN_ggml_backend_dev_count)get_ggml_proc(ggml, ggml_base, "ggml_backend_dev_count");
		auto fn_dev_get = (PFN_ggml_backend_dev_get)get_ggml_proc(ggml, ggml_base, "ggml_backend_dev_get");
		auto fn_dev_name = (PFN_ggml_backend_dev_name)get_ggml_proc(ggml, ggml_base, "ggml_backend_dev_name");
		auto fn_dev_desc = (PFN_ggml_backend_dev_description)get_ggml_proc(ggml, ggml_base, "ggml_backend_dev_description");
		auto fn_dev_type = (PFN_ggml_backend_dev_type)get_ggml_proc(ggml, ggml_base, "ggml_backend_dev_type");

		if (fn_load_all && fn_dev_count && fn_dev_get && fn_dev_name && fn_dev_type)
		{
			char u8_dll_dir[MAX_PATH] = {};
			WideCharToMultiByte(CP_UTF8, 0, dll_dir, -1, u8_dll_dir, MAX_PATH, nullptr, nullptr);
			fn_load_all(u8_dll_dir);

			const size_t n = fn_dev_count();
			for (size_t i = 0; i < n; ++i)
			{
				ggml_backend_dev_t dev = fn_dev_get(i);
				if (!dev) continue;
				const auto type = fn_dev_type(dev);
				if (type != GGML_BACKEND_DEVICE_TYPE_GPU && type != GGML_BACKEND_DEVICE_TYPE_IGPU)
					continue;
				const char* cname = fn_dev_name(dev);
				if (!cname || !cname[0]) continue;
				const char* cdesc = fn_dev_desc ? fn_dev_desc(dev) : nullptr;
				std::string name = cname;
				std::string desc = cdesc ? cdesc : "";
				std::string label = desc.empty() ? name : (name + " - " + desc);
				if (type == GGML_BACKEND_DEVICE_TYPE_IGPU)
					label += " (iGPU)";
				int cnt = MultiByteToWideChar(CP_UTF8, 0, label.c_str(), -1, nullptr, 0);
				std::wstring wlabel(cnt > 1 ? cnt - 1 : 0, L'\0');
				if (cnt > 1)
					MultiByteToWideChar(CP_UTF8, 0, label.c_str(), -1, wlabel.data(), cnt);
				gpu_devices.push_back({ name, wlabel });
			}

			if (fn_reg_count && fn_reg_get && fn_unload)
			{
				while (true)
				{
					size_t rc = fn_reg_count();
					if (rc == 0) break;
					ggml_backend_reg_t reg = fn_reg_get(rc - 1);
					if (reg) fn_unload(reg);
				}
			}
		}
		FreeLibrary(ggml);
	}
}

struct ReferenceImage 
{
	unsigned char* rgba = nullptr;
	int w = 0, h = 0;
	unsigned char* thumb_rgba = nullptr;
	int thumb_w = 0, thumb_h = 0;
	RECT render_rect = {};
	RECT close_rect = {};
};
static std::vector<ReferenceImage> reference_images;
void clear_ref_images()
{
	for (auto& img : reference_images)
	{
		if (img.rgba) free(img.rgba);
		if (img.thumb_rgba) free(img.thumb_rgba);
	}
	reference_images.clear();
}
int get_ref_container_height()
{
	if (mode == MODE::IMAGE_EDIT || mode == MODE::VIDEO || mode == MODE::ASK)
	{
		return reference_image_area_height;
	}
	return 0;
}
int get_settings_bar_height()
{
	return mode == MODE::VIDEO ? settings_bar_height : 0;
}

// video player stuff
#define IDT_VIDEO 1003
static Microsoft::WRL::ComPtr<IMFMediaEngine> g_mediaEngine;
static Microsoft::WRL::ComPtr<IMFDXGIDeviceManager> g_dxgiManager;
static bool has_video = false;
static bool video_playing = false;
static bool video_paused = false;
static bool video_ready = false; // LOADEDDATA / CANPLAY received
static bool video_autoplay = false;
static bool video_need_resize = false; // resize window to native video size once ready
static std::wstring current_video_path;
static unsigned char* video_frame_rgba = nullptr; // BGRA top-down for paint
static int video_frame_w = 0, video_frame_h = 0;
static CRITICAL_SECTION video_cs;
static bool video_cs_inited = false;
static Microsoft::WRL::ComPtr<ID3D11Device> g_d3dDevice;
static Microsoft::WRL::ComPtr<ID3D11DeviceContext> g_d3dContext;
static Microsoft::WRL::ComPtr<ID3D11Texture2D> g_videoTex;
static Microsoft::WRL::ComPtr<ID3D11Texture2D> g_stagingTex;
static int g_texW = 0, g_texH = 0;
static UINT g_dxgiResetToken = 0;
static RECT btn_play_rect = {}, btn_pause_rect = {}, btn_stop_rect = {};
static RECT video_seek_rect = {};
static bool video_seeking = false; // user is dragging the seek thumb
static double video_seek_preview = -1.0; // preview time while dragging (-1 = none)
static const int VIDEO_CTRL_H = 36;
static const int VIDEO_SEEK_H = 6;
static const int VIDEO_SEEK_HIT = 16; // taller hit area than visual track

class MediaEngineNotify : public IMFMediaEngineNotify
{
	long m_ref = 1;
public:
	STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override
	{
		if (riid == __uuidof(IUnknown) || riid == __uuidof(IMFMediaEngineNotify))
		{
			*ppv = static_cast<IMFMediaEngineNotify*>(this);
			AddRef();
			return S_OK;
		}
		*ppv = nullptr;
		return E_NOINTERFACE;
	}
	STDMETHODIMP_(ULONG) AddRef() override { return InterlockedIncrement(&m_ref); }
	STDMETHODIMP_(ULONG) Release() override
	{
		long r = InterlockedDecrement(&m_ref);
		if (r == 0) delete this;
		return r;
	}
	STDMETHODIMP EventNotify(DWORD event, DWORD_PTR param1, DWORD param2) override
	{
		switch (event)
		{
		case MF_MEDIA_ENGINE_EVENT_LOADEDDATA:
		case MF_MEDIA_ENGINE_EVENT_CANPLAY:
			video_ready = true;
			if (window) PostMessage(window, WM_APP + 2, 0, 0);
			break;
		case MF_MEDIA_ENGINE_EVENT_PLAY:
			video_playing = true; video_paused = false;
			if (window) PostMessage(window, WM_APP + 3, 0, 0);
			break;
		case MF_MEDIA_ENGINE_EVENT_PAUSE:
			video_playing = false; video_paused = true;
			if (window) PostMessage(window, WM_APP + 3, 0, 0);
			break;
		case MF_MEDIA_ENGINE_EVENT_ENDED:
			video_playing = false; video_paused = false;
			if (window) PostMessage(window, WM_APP + 3, 0, 0);
			break;
		case MF_MEDIA_ENGINE_EVENT_ERROR:
			video_playing = false; video_paused = false; video_ready = false;
			if (window) PostMessage(window, WM_APP + 3, 0, 0);
			break;
		}
		return S_OK;
	}
};
static MediaEngineNotify* g_notify = nullptr;

void clear_video_player()
{
	if (window) KillTimer(window, IDT_VIDEO);
	if (g_mediaEngine)
	{
		g_mediaEngine->Shutdown();
		g_mediaEngine.Reset();
	}
	// Keep D3D device / DXGI manager alive for next video
	has_video = false;
	video_playing = false;
	video_paused = false;
	video_ready = false;
	video_autoplay = false;
	video_need_resize = false;
	video_seeking = false;
	video_seek_preview = -1.0;
	current_video_path.clear();
	g_videoTex.Reset();
	g_stagingTex.Reset();
	g_texW = g_texH = 0;
	if (video_cs_inited)
	{
		EnterCriticalSection(&video_cs);
		if (video_frame_rgba) { free(video_frame_rgba); video_frame_rgba = nullptr; }
		video_frame_w = video_frame_h = 0;
		LeaveCriticalSection(&video_cs);
	}
	if (window) InvalidateRect(window, NULL, TRUE);
}
bool ensure_d3d()
{
	if (g_d3dDevice) return true;
	D3D_FEATURE_LEVEL level;
	UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
	HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags, nullptr, 0,
		D3D11_SDK_VERSION, &g_d3dDevice, &level, &g_d3dContext);
	if (FAILED(hr))
	{
		hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0,
			D3D11_SDK_VERSION, &g_d3dDevice, &level, &g_d3dContext);
	}
	if (FAILED(hr) || !g_d3dDevice) return false;

	// Required for Media Engine / multi-threaded access
	Microsoft::WRL::ComPtr<ID3D10Multithread> mt;
	if (SUCCEEDED(g_d3dDevice.As(&mt)))
		mt->SetMultithreadProtected(TRUE);

	hr = MFCreateDXGIDeviceManager(&g_dxgiResetToken, &g_dxgiManager);
	if (FAILED(hr)) return false;
	hr = g_dxgiManager->ResetDevice(g_d3dDevice.Get(), g_dxgiResetToken);
	return SUCCEEDED(hr);
}
bool ensure_textures(int w, int h)
{
	if (!ensure_d3d()) return false;
	if (g_videoTex && g_texW == w && g_texH == h) return true;
	g_videoTex.Reset();
	g_stagingTex.Reset();
	g_texW = w; g_texH = h;

	D3D11_TEXTURE2D_DESC desc = {};
	desc.Width = w;
	desc.Height = h;
	desc.MipLevels = 1;
	desc.ArraySize = 1;
	desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
	desc.SampleDesc.Count = 1;
	desc.Usage = D3D11_USAGE_DEFAULT;
	desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
	HRESULT hr = g_d3dDevice->CreateTexture2D(&desc, nullptr, &g_videoTex);
	if (FAILED(hr)) return false;

	desc.Usage = D3D11_USAGE_STAGING;
	desc.BindFlags = 0;
	desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	hr = g_d3dDevice->CreateTexture2D(&desc, nullptr, &g_stagingTex);
	return SUCCEEDED(hr);
}
bool init_media_engine()
{
	if (g_mediaEngine) return true;
	if (!video_cs_inited)
	{
		InitializeCriticalSection(&video_cs);
		video_cs_inited = true;
	}
	if (!ensure_d3d()) return false;

	HRESULT hr = MFStartup(MF_VERSION);
	if (FAILED(hr)) return false;

	Microsoft::WRL::ComPtr<IMFMediaEngineClassFactory> factory;
	hr = CoCreateInstance(CLSID_MFMediaEngineClassFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory));
	if (FAILED(hr)) return false;

	Microsoft::WRL::ComPtr<IMFAttributes> attrs;
	hr = MFCreateAttributes(&attrs, 3);
	if (FAILED(hr)) return false;

	g_notify = new MediaEngineNotify();
	hr = attrs->SetUnknown(MF_MEDIA_ENGINE_CALLBACK, g_notify);
	if (FAILED(hr)) { g_notify->Release(); g_notify = nullptr; return false; }

	// Share our D3D device with the Media Engine (required for TransferVideoFrame)
	hr = attrs->SetUnknown(MF_MEDIA_ENGINE_DXGI_MANAGER, g_dxgiManager.Get());
	if (FAILED(hr)) return false;

	attrs->SetUINT32(MF_MEDIA_ENGINE_VIDEO_OUTPUT_FORMAT, DXGI_FORMAT_B8G8R8A8_UNORM);

	// Frame-server mode (0) so we pull frames with TransferVideoFrame
	hr = factory->CreateInstance(0, attrs.Get(), &g_mediaEngine);
	return SUCCEEDED(hr) && g_mediaEngine;
}
bool load_video_file(const wchar_t* path, bool fit_window = true)
{
	if (!path || !path[0]) return false;
	if (!init_media_engine()) return false;

	if (g_mediaEngine)
	{
		g_mediaEngine->Pause();
		g_mediaEngine->SetCurrentTime(0.0);
	}

	video_ready = false;
	video_autoplay = false;
	// Only resize for new opens (drag-drop / generate) — not for undo/redo, matching images
	video_need_resize = fit_window;
	video_playing = false;
	video_paused = false;

	// Prefer file:/// URL — more reliable for local paths with Media Engine
	std::wstring url;
	if (wcsncmp(path, L"file:", 5) == 0 || wcsncmp(path, L"http", 4) == 0)
	{
		url = path;
	}
	else
	{
		url = L"file:///";
		for (const wchar_t* p = path; *p; ++p)
		{
			if (*p == L'\\') url += L'/';
			else if (*p == L' ') url += L"%20";
			else if (*p == L'%') url += L"%25";
			else if (*p == L'#') url += L"%23";
			else if (*p == L'?') url += L"%3F";
			else url += *p;
		}
	}
	BSTR bstr = SysAllocString(url.c_str());
	if (!bstr) return false;
	HRESULT hr = g_mediaEngine->SetSource(bstr);
	SysFreeString(bstr);
	if (FAILED(hr)) return false;

	hr = g_mediaEngine->Load();
	if (FAILED(hr)) return false;

	current_video_path = path;
	has_video = true;
	if (window) SetTimer(window, IDT_VIDEO, 33, NULL); // ~30 fps transfer
	return true;
}
void video_play()
{
	if (!g_mediaEngine || !has_video) return;
	if (video_ready)
	{
		g_mediaEngine->Play();
		video_playing = true;
		video_paused = false;
	}
	else
	{
		// Play as soon as LOADEDDATA arrives
		video_autoplay = true;
	}
}
void video_pause()
{
	if (g_mediaEngine && has_video)
	{
		g_mediaEngine->Pause();
		video_playing = false;
		video_paused = true;
		video_autoplay = false;
	}
}
void video_stop()
{
	if (g_mediaEngine && has_video)
	{
		g_mediaEngine->Pause();
		g_mediaEngine->SetCurrentTime(0.0);
		video_playing = false;
		video_paused = false;
		video_autoplay = false;
		video_seek_preview = -1.0;
		if (window) InvalidateRect(window, NULL, FALSE);
	}
}
double video_get_duration()
{
	if (!g_mediaEngine || !has_video) return 0.0;
	double d = g_mediaEngine->GetDuration();
	if (d <= 0.0 || d != d) return 0.0; // NaN / unknown
	return d;
}
double video_get_current_time()
{
	if (!g_mediaEngine || !has_video) return 0.0;
	if (video_seeking && video_seek_preview >= 0.0) return video_seek_preview;
	double t = g_mediaEngine->GetCurrentTime();
	if (t < 0.0 || t != t) return 0.0;
	return t;
}
void video_seek_to(double t)
{
	if (!g_mediaEngine || !has_video) return;
	double d = video_get_duration();
	if (d > 0.0)
	{
		if (t < 0.0) t = 0.0;
		if (t > d) t = d;
	}
	else if (t < 0.0) t = 0.0;
	g_mediaEngine->SetCurrentTime(t);
}
void video_seek_from_x(int mouse_x)
{
	double d = video_get_duration();
	if (d <= 0.0) return;
	int left = video_seek_rect.left;
	int width = video_seek_rect.right - video_seek_rect.left;
	if (width < 1) return;
	float u = (float)(mouse_x - left) / (float)width;
	if (u < 0.f) u = 0.f;
	if (u > 1.f) u = 1.f;
	video_seek_preview = u * d;
	video_seek_to(video_seek_preview);
}
void transfer_video_frame()
{
	if (!g_mediaEngine || !has_video) return;

	// Only transfer when a new frame is available
	LONGLONG pts = 0;
	HRESULT tickHr = g_mediaEngine->OnVideoStreamTick(&pts);
	if (tickHr != S_OK) return; // S_FALSE = no new frame

	DWORD nw = 0, nh = 0;
	g_mediaEngine->GetNativeVideoSize(&nw, &nh);
	if (nw == 0 || nh == 0) return;

	// Keep native resolution in w/h (same role as image pixel size)
	if ((int)nw != w || (int)nh != h)
	{
		w = (int)nw;
		h = (int)nh;
	}

	// Keep native resolution; paint scales to the window the same way as still images
	int tw = (int)nw, th = (int)nh;
	if (tw < 1) tw = 1; if (th < 1) th = 1;

	if (!ensure_textures(tw, th)) return;

	MFVideoNormalizedRect src = { 0.f, 0.f, 1.f, 1.f };
	RECT dst = { 0, 0, tw, th };
	MFARGB border = { 0, 0, 0, 0 };
	HRESULT hr = g_mediaEngine->TransferVideoFrame(g_videoTex.Get(), &src, &dst, &border);
	if (FAILED(hr)) return;

	g_d3dContext->CopyResource(g_stagingTex.Get(), g_videoTex.Get());
	D3D11_MAPPED_SUBRESOURCE mapped = {};
	if (FAILED(g_d3dContext->Map(g_stagingTex.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return;

	EnterCriticalSection(&video_cs);
	if (video_frame_rgba && (video_frame_w != tw || video_frame_h != th))
	{
		free(video_frame_rgba);
		video_frame_rgba = nullptr;
	}
	if (!video_frame_rgba)
	{
		video_frame_rgba = (unsigned char*)malloc((size_t)tw * th * 4);
		video_frame_w = tw;
		video_frame_h = th;
	}
	if (video_frame_rgba)
	{
		const BYTE* srcRow = (const BYTE*)mapped.pData;
		for (int y = 0; y < th; ++y)
		{
			memcpy(video_frame_rgba + (size_t)y * tw * 4, srcRow + y * mapped.RowPitch, (size_t)tw * 4);
		}
	}
	LeaveCriticalSection(&video_cs);
	g_d3dContext->Unmap(g_stagingTex.Get(), 0);
}
bool is_video_extension(const wchar_t* path)
{
	if (!path) return false;
	const wchar_t* ext = wcsrchr(path, L'.');
	if (!ext) return false;
	return _wcsicmp(ext, L".mp4") == 0 || _wcsicmp(ext, L".avi") == 0 ||
		_wcsicmp(ext, L".mkv") == 0 || _wcsicmp(ext, L".wmv") == 0 ||
		_wcsicmp(ext, L".mov") == 0 || _wcsicmp(ext, L".webm") == 0 ||
		_wcsicmp(ext, L".m4v") == 0;
}

static const int scale_presets[] = { 50,100,200,300 };

struct ResolutionPreset { int w, h; };
static const ResolutionPreset resolution_presets[] = {
	{512, 512},
	{1024, 1024},
	{640, 480},
	{800, 600},
	{1280, 720},
	{1920, 1080},
	{480, 640},
	{960, 1280}
};

struct HistoryEntry
{
	unsigned char* data;
	int size;
	int w, h;
	std::wstring prompt;
	std::wstring video_path; // if non-empty, this entry is a video
};
static std::vector<HistoryEntry> history;
static int history_index = -1;
static std::atomic<bool> unsaved_preview{ false };
static const int max_history_count = 100;

void get_content_size(int& out_w, int& out_h)
{
	if (has_video)
	{
		if (g_mediaEngine)
		{
			DWORD nw = 0, nh = 0;
			g_mediaEngine->GetNativeVideoSize(&nw, &nh);
			if (nw > 0 && nh > 0)
			{
				out_w = (int)nw;
				out_h = (int)nh;
				return;
			}
		}
		if (video_frame_w > 0 && video_frame_h > 0)
		{
			out_w = video_frame_w;
			out_h = video_frame_h;
			return;
		}
	}
	out_w = w;
	out_h = h;
}

void resize_window_to_image()
{
	if (window && IsZoomed(window))
		return;
	int cw = w, ch = h;
	get_content_size(cw, ch);
	if (cw < 1) cw = 1;
	if (ch < 1) ch = 1;
	RECT rc = { 0, 0, cw, ch + get_ref_container_height() + splitter_thickness + button_height + text_height + get_settings_bar_height() };
	AdjustWindowRect(&rc, (DWORD)GetWindowLongPtr(window, GWL_STYLE), GetMenu(window) != NULL);
	SetWindowPos(window, NULL, 0, 0, rc.right - rc.left, rc.bottom - rc.top, SWP_NOMOVE | SWP_NOZORDER | SWP_FRAMECHANGED);
}

bool get_vram(uint64_t& vram_used, uint64_t& vram_total)
{
	static Microsoft::WRL::ComPtr<IDXGIFactory4> factory;
	static bool factory_tried = false;

	bool has_vram = false;

	if (!factory_tried)
	{
		factory_tried = true;
		CreateDXGIFactory1(IID_PPV_ARGS(&factory));
	}

	if (factory)
	{
		// Pick the discrete GPU with the most dedicated VRAM (skip software adapters)
		Microsoft::WRL::ComPtr<IDXGIAdapter1> bestAdapter;
		SIZE_T bestDedicated = 0;

		for (UINT i = 0; ; ++i)
		{
			Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
			if (FAILED(factory->EnumAdapters1(i, &adapter)))
				break;

			DXGI_ADAPTER_DESC1 desc = {};
			if (FAILED(adapter->GetDesc1(&desc)))
				continue;

			// Skip Microsoft Basic Render Driver / software adapters
			if (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)
				continue;

			if (desc.DedicatedVideoMemory > bestDedicated)
			{
				bestDedicated = desc.DedicatedVideoMemory;
				bestAdapter = adapter;
			}
		}

		if (bestAdapter)
		{
			Microsoft::WRL::ComPtr<IDXGIAdapter3> adapter3;
			if (SUCCEEDED(bestAdapter.As(&adapter3)))
			{
				DXGI_QUERY_VIDEO_MEMORY_INFO localInfo = {};
				if (SUCCEEDED(adapter3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &localInfo)))
				{
					vram_used = localInfo.CurrentUsage;
					// Prefer the driver's reported budget; fall back to dedicated size from desc
					vram_total = localInfo.Budget ? localInfo.Budget : bestDedicated;
					if (vram_total == 0)
						vram_total = bestDedicated;
					has_vram = (vram_total > 0);
				}
			}

			// Fallback if QueryVideoMemoryInfo is unavailable: still report dedicated VRAM size
			if (!has_vram && bestDedicated > 0)
			{
				vram_total = bestDedicated;
				has_vram = true;
			}
		}
	}
	return has_vram;
}
void get_memory_status_string(wchar_t* out, size_t out_chars)
{
	out[0] = 0;

	static auto format_gib = [](wchar_t* buf, size_t buf_chars, unsigned long long bytes) {
		double gib = (double)bytes / (1024.0 * 1024.0 * 1024.0);
		_snwprintf(buf, buf_chars, L"%.1f", gib);
	};

	// --- System RAM ---
	MEMORYSTATUSEX memInfo = {};
	memInfo.dwLength = sizeof(MEMORYSTATUSEX);
	unsigned long long ram_total = 0, ram_used = 0;
	if (GlobalMemoryStatusEx(&memInfo))
	{
		ram_total = memInfo.ullTotalPhys;
		ram_used = ram_total - memInfo.ullAvailPhys;
	}
	wchar_t ram_used_s[32] = {}, ram_total_s[32] = {};
	format_gib(ram_used_s, 32, ram_used);
	format_gib(ram_total_s, 32, ram_total);

	uint64_t vram_used = 0, vram_total = 0;
	bool has_vram = get_vram(vram_used, vram_total);
	if (has_vram && vram_total > 0)
	{
		wchar_t vram_used_s[32] = {}, vram_total_s[32] = {};
		format_gib(vram_used_s, 32, vram_used);
		format_gib(vram_total_s, 32, vram_total);
		_snwprintf(out, out_chars, L"RAM %s/%s GB | VRAM %s/%s GB", ram_used_s, ram_total_s, vram_used_s, vram_total_s);
	}
	else
	{
		_snwprintf(out, out_chars, L"RAM %s/%s GB", ram_used_s, ram_total_s);
	}
}

// Lays out the always-visible video settings bar (between the prompt textbox and the bottom buttons)
void layout_video_settings_bar(int y)
{
	if (!hCmbVideoFps || !hCmbVideoSeconds || !hLblVideoFps || !hLblVideoSeconds)
		return;
	const bool visible = get_settings_bar_height() > 0;
	const int show = visible ? SW_SHOW : SW_HIDE;
	ShowWindow(hLblVideoFps, show);
	ShowWindow(hCmbVideoFps, show);
	ShowWindow(hLblVideoSeconds, show);
	ShowWindow(hCmbVideoSeconds, show);
	if (!visible)
		return;

	// Measure label text widths with the settings font
	auto measure = [](HWND hLabel) -> int {
		wchar_t text[64] = {};
		GetWindowText(hLabel, text, ARRAYSIZE(text));
		HDC dc = GetDC(hLabel);
		HFONT old = (HFONT)SelectObject(dc, hSettingsFont);
		SIZE sz = {};
		GetTextExtentPoint32(dc, text, (int)wcslen(text), &sz);
		SelectObject(dc, old);
		ReleaseDC(hLabel, dc);
		return sz.cx;
	};

	const int margin = 8;
	const int label_gap = 6;
	const int combo_list_h = 300; // dropdown list height
	const int group_gap = 8;

	// Height of the closed combobox is determined by its font; center it vertically in the bar
	RECT crc = {};
	GetWindowRect(hCmbVideoFps, &crc);
	int combo_h = crc.bottom - crc.top;
	if (combo_h <= 0 || combo_h > settings_bar_height) combo_h = settings_bar_height - 8;
	const int combo_y = y + (settings_bar_height - combo_h) / 2;

	const int lw_fps = measure(hLblVideoFps) + 4;
	const int lw_sec = measure(hLblVideoSeconds) + 4;
	const int combo_w = max(40, (w2 - margin * 2 - group_gap - label_gap * 2 - lw_fps - lw_sec) / 2);
	int x = margin;
	auto place = [&](HWND label, HWND combo, int width) {
		MoveWindow(label, x, y, width, settings_bar_height, TRUE);
		x += width + label_gap;
		MoveWindow(combo, x, combo_y, combo_w, combo_list_h, TRUE);
		x += combo_w + group_gap;
	};
	place(hLblVideoFps, hCmbVideoFps, lw_fps);
	place(hLblVideoSeconds, hCmbVideoSeconds, lw_sec);
}

// LTX accepts keyframes. Only H3 Ref2VA supports free-standing
// image references with no starting frame in the bundled video API.
static VIDEO_MODEL video_request_model()
{
	if (!has_video && !rgba && !reference_images.empty() &&
		video_model == VIDEO_MODEL::LTX_2_5)
		return VIDEO_MODEL::MINIMAX_H3;
	return video_model;
}

// Each bit is persisted per mode. Keep existing bit assignments stable.
namespace lora
{
	constexpr DWORD DeJPEG = 1u << 0;
	constexpr DWORD PixelArt = 1u << 1;
	constexpr DWORD Eyes = 1u << 2;
	constexpr DWORD Realism = 1u << 3;
	constexpr DWORD Consistency = 1u << 4;
	constexpr DWORD Angle = 1u << 5;
	constexpr DWORD Face = 1u << 6;
	// Bit 7 retired (Viggle Turbo).
	constexpr DWORD Exposure = 1u << 8;
	constexpr DWORD Light = 1u << 9;
	constexpr DWORD Character = 1u << 10;
	constexpr DWORD People = 1u << 11;
	constexpr DWORD Camera = 1u << 12;
	constexpr DWORD Physics = 1u << 13;
	struct Preset
	{
		DWORD bit;
		const wchar_t* name;
		float strength;
		const wchar_t* repo;
		const wchar_t* file;
		UINT64 bytes;
		const wchar_t* ref_file = nullptr;
		UINT64 ref_bytes = 0;
	};
	constexpr Preset presets[] = {
		{ DeJPEG, L"DeJPEG", 1.0f, L"wcde/Z-Image-Turbo-DeJPEG-Lora",
			L"dejpeg_v3.safetensors", 680326512ULL },
		{ PixelArt, L"Pixel art", 1.0f, L"tarn59/pixel_art_style_lora_z_image_turbo",
			L"pixel_art_style_z_image_turbo.safetensors", 170128328ULL },
		{ Eyes, L"Detailed Eyes", 1.0f, L"bdsqlsz/qinglong_DetailedEyes_Z-Image",
			L"qinglong_detailedeye_z-imageV2comfy.safetensors", 381587708ULL },
		{ Realism, L"Realism", 1.0f, L"suayptalha/Z-Image-Turbo-Realism-LoRA",
			L"pytorch_lora_weights.safetensors", 85094800ULL },
		{ Consistency, L"Consistency V2", 1.0f, L"dx8152/Flux2-Klein-9B-Consistency",
			L"Flux2-Klein-9B-consistency-V2.safetensors", 331379608ULL },
		{ Angle, L"Sint Angle", 1.0f, L"Sapiensinteticos/Sint-Angle-FLUX-3-Klein-LoRA",
			L"sint-angle-flux-3-klein_klein-1-0.safetensors", 80381360ULL },
		{ Face, L"Best Face Swap", 1.0f, L"Alissonerdx/BFS-Best-Face-Swap",
			L"bfs_head_v1.1_qwen_2.1.safetensors", 260096144ULL },
		{ Exposure, L"Natural Exposure", 1.0f, L"prithivMLmods/Qwen-Image-2.1-Natural-Exposure-LoRA",
			L"Qwen-Image-2.1-Natural-Exposure-LoRA-4000.safetensors", 83943952ULL },
		{ Light, L"LightX2V Turbo", 1.0f, L"lightx2v/Minimax-h3-Turbo",
			L"minimax_h3_fl2v_turbo_4step_v1.3_768p_comfyui_bf16.safetensors", 1956193000ULL,
			L"minimax_h3_ref2v_turbo_4step_v1.0_768p_comfyui_bf16.safetensors", 1956193000ULL },
		{ Character, L"Character Swap", 1.0f, L"akatz-ai/MiniMax-H3-Character-Swap-LoRA",
			L"h3_character_swap_v1.5.safetensors", 155110792ULL },
		{ People, L"Realism People", 1.0f, L"fal/MiniMax-H3-Realism-People-LoRA",
			L"h3-realism-people-t2v-i2v-r2v.safetensors", 131229656ULL },
		{ Camera, L"Camera Motion", 0.9f, L"Jojocodex/minimax-h3-Camera-Motion-lora",
			L"camera_motion_h3_lora_v1_3000_pruned.safetensors", 155109680ULL },
		{ Physics, L"Spatial Physics", 0.4f, L"Jojocodex/minimax-h3-spatial-physics-lora",
			L"wushu_spatial_physics_clean_3000_pruned.safetensors", 155109672ULL },
	};
	constexpr int menu_base = 1600;
	constexpr int clear = 1699;
	static DWORD generate = 0, edit = 0, video = 0;

	static DWORD& selection(MODE m)
	{
		return m == MODE::VIDEO ? video : m == MODE::IMAGE_EDIT ? edit : generate;
	}

	static IMAGE_MODEL image_for_mode()
	{
		if (mode == MODE::IMAGE_EDIT)
		{
			switch (edit_model)
			{
			case EDIT_MODEL::FLUX2_KLEIN_9B: return IMAGE_MODEL::FLUX2_KLEIN_9B;
			case EDIT_MODEL::FLUX3_KLEIN: return IMAGE_MODEL::FLUX3_KLEIN;
			case EDIT_MODEL::QWEN_IMAGE_2_1: return IMAGE_MODEL::QWEN_IMAGE_2_1;
			case EDIT_MODEL::MOSS_IMAGE: return IMAGE_MODEL::MOSS_IMAGE;
			}
		}
		return image_model;
	}

	static DWORD available(MODE m, IMAGE_MODEL image, VIDEO_MODEL movie)
	{
		if (m == MODE::VIDEO)
			return movie == VIDEO_MODEL::MINIMAX_H3 ? Light | Character | People | Camera | Physics : 0;
		if (m == MODE::ASK) return 0;
		const bool editing = m == MODE::IMAGE_EDIT;
		switch (image)
		{
		case IMAGE_MODEL::Z_IMAGE_TURBO: return editing ? 0 : DeJPEG | PixelArt | Eyes | Realism;
		case IMAGE_MODEL::FLUX2_KLEIN_9B: return editing ? Consistency : 0;
		case IMAGE_MODEL::FLUX3_KLEIN: return editing ? Angle : 0;
		case IMAGE_MODEL::QWEN_IMAGE_2_1: return editing ? Face | Exposure : 0;
		default: return 0;
		}
	}

	static void apply_triggers(DWORD mask, std::string& prompt)
	{
		auto prepend = [&](DWORD bit, const char* text) {
			if ((mask & bit) && prompt.find(text) == std::string::npos)
				prompt = std::string(text) + " " + prompt;
		};
		prepend(PixelArt, "Pixel art style.");
		prepend(Realism, "Realism");
		prepend(Exposure, "Transform the image with balanced neutral exposure.");
		prepend(Face, "Replace the head in <image1> with the head from <image2>.");
		prepend(Character, "Replace the selected person in <Video 1> with the character in <Picture 1>.");
		prepend(Camera, "camera motion,");
		prepend(People, "r34l1sm");
		if ((mask & Angle) && prompt.empty()) prompt = "Orbit the camera 90 degrees to the right around the subject.";
	}
}

// Publish the counter and label together. SD callback strings are borrowed
// only for the duration of the callback, and painting runs on the UI thread.
struct GenerationProgress
{
	int percent = -1; // unknown total
	std::wstring label;
	bool downloading = false;
};
static std::mutex progress_mutex;
static GenerationProgress generation_progress;

static GenerationProgress current_progress()
{
	std::lock_guard lock(progress_mutex);
	return generation_progress;
}

static void set_progress(std::wstring label, int percent = -1, bool downloading = false)
{
	{
		std::lock_guard lock(progress_mutex);
		if (generation_progress.percent == percent && generation_progress.label == label &&
			generation_progress.downloading == downloading) return;
		generation_progress = { percent, std::move(label), downloading };
	}
	if (window) InvalidateRect(window, nullptr, FALSE);
}

static std::wstring progress_text(const char* text)
{
	if (!text || !*text) return {};
	int count = MultiByteToWideChar(CP_UTF8, 0, text, -1, nullptr, 0);
	if (count <= 1) return {};
	std::wstring value(count, 0);
	MultiByteToWideChar(CP_UTF8, 0, text, -1, value.data(), count);
	value.pop_back();
	std::replace(value.begin(), value.end(), L'_', L' ');
	return value;
}

static void report_sd_progress(const sd_generation_progress_t& p)
{
	const std::string_view stage = p.stage ? p.stage : "";
	std::wstring label;
	if (stage == "sampling") {
		label = L"Sampling";
		auto sample = static_cast<const sd_sampling_progress_t*>(p.stage_data);
		if (sample && sample->sample_pass > 1)
			label += L" \u00b7 Pass " + std::to_wstring(sample->sample_pass);
	}
	else if (stage == "loading") label = L"Loading weights";
	else if (stage == "preparing") label = L"Preparing model";
	else if (stage == "executing") label = L"Running model";
	else if (stage == "encode_prompt") label = L"Encoding prompt";
	else if (stage == "vae_encode") label = L"Encoding input";
	else if (stage == "vae_decode") label = L"Decoding output";
	else if (stage == "audio_vae_encode") label = L"Encoding audio";
	else if (stage == "audio_vae_decode" || stage == "audio_decode") label = L"Decoding audio";
	else if (stage == "tiling") label = L"Processing tiles";
	else {
		label = progress_text(p.stage);
		if (label.empty()) label = L"Generating";
		else label[0] = towupper(label[0]);
	}

	int percent = -1;
	if (p.total > 0) {
		const auto done = std::clamp<int64_t>(p.completed, 0, p.total);
		percent = int(100.0 * done / p.total);
		label += L" \u00b7 " + std::to_wstring(done) + L"/" + std::to_wstring(p.total);
		if (stage == "sampling") label += L" steps";
		else if (stage != "tiling" && p.unit && *p.unit) label += L" " + progress_text(p.unit);
	}
	if (p.detail && *p.detail && stage != p.detail)
		label += L" \u00b7 " + progress_text(p.detail);
	set_progress(std::move(label), percent);
}

void redraw()
{
	wchar_t mem_status[128] = {};
	get_memory_status_string(mem_status, 128);

	wchar_t text[1024] = {};
	const int percent = current_progress().percent;
	if (is_generating.load() && percent >= 0)
	{
		_snwprintf(text, ARRAYSIZE(text), L"mini-ai %dx%dpx (%d%%) | %s", w2, h2, percent, mem_status);
	}
	else
	{
		_snwprintf(text, sizeof(text) / sizeof(wchar_t), L"mini-ai %dx%dpx | %s", w2, h2, mem_status);
	}
	SetWindowText(window, text);


	if (is_generating.load())
	{
		SetWindowText(hBtnGenerate, L"\x23F9 STOP");
	}
	else
	{
		switch (mode)
		{
		default:
		case MODE::IMAGE_GENERATE:
			SetWindowText(hBtnGenerate, L"\u2728 Image \u2728");
			break;
		case MODE::IMAGE_EDIT:
			SetWindowText(hBtnGenerate, L"\u2728 Edit \u2728");
			break;
		case MODE::ASK:
			SetWindowText(hBtnGenerate, L"\u2728 Ask \u2728");
			break;
		case MODE::VIDEO:
			SetWindowText(hBtnGenerate, video_request_model() != video_model ? L"Minimax H3" : L"\u2728 Video \u2728");
			break;
		}
	}

	EnterCriticalSection(&image_cs);
	disp_w = 0;
	disp_h = 0;
	if (w2 > 0 && h2 > 0 && rgba && w > 0 && h > 0)
	{
		// Scale to maximize size inside the display area while preserving aspect ratio
		const float src_aspect = (float)w / (float)h;
		if ((float)w2 / src_aspect <= (float)h2)
		{
			// Limited by width
			disp_w = w2;
			disp_h = (int)((float)w2 / src_aspect + 0.5f);
			if (disp_h < 1) disp_h = 1;
		}
		else
		{
			// Limited by height
			disp_h = h2;
			disp_w = (int)((float)h2 * src_aspect + 0.5f);
			if (disp_w < 1) disp_w = 1;
		}
		const size_t needed = (size_t)disp_w * disp_h * 4;
		if (!rgba2) rgba2_cap = 0;
		if (needed > rgba2_cap)
		{
			unsigned char* grown = (unsigned char*)realloc(rgba2, needed);
			if (grown)
			{
				rgba2 = grown;
				rgba2_cap = needed;
			}
			else
			{
				free(rgba2);
				rgba2 = nullptr;
				rgba2_cap = 0;
			}
		}
		if (rgba2)
		{
			if (disp_w == w && disp_h == h)
				memcpy(rgba2, rgba, needed);
			else
				stbir_resize_uint8_srgb(rgba, w, h, 0, rgba2, disp_w, disp_h, 0, STBIR_RGBA);
		}
	}
	else if (rgba2)
	{
		free(rgba2);
		rgba2 = nullptr;
		rgba2_cap = 0;
	}
	LeaveCriticalSection(&image_cs);

	int y = h2 + get_ref_container_height() + splitter_thickness;

	if (hEdit)
	{
		MoveWindow(hEdit, 0, y, w2, text_height, TRUE);
		y += text_height;
	}

	layout_video_settings_bar(y);
	y += get_settings_bar_height();

	if (hBtnLoad)		MoveWindow(hBtnLoad, 0, y, button_height, button_height, TRUE);
	if (hBtnSave)		MoveWindow(hBtnSave, button_height, y, button_height, button_height, TRUE);
	if (hBtnCopy)		MoveWindow(hBtnCopy, button_height * 2, y, button_height, button_height, TRUE);
	if (hBtnClear)		MoveWindow(hBtnClear, button_height * 3, y, button_height, button_height, TRUE);
	if (hBtnUndo)		MoveWindow(hBtnUndo, button_height * 4, y, button_height, button_height, TRUE);
	if (hBtnRedo)		MoveWindow(hBtnRedo, button_height * 5, y, button_height, button_height, TRUE);
	if (hBtnGenerate)	MoveWindow(hBtnGenerate, button_height * 6, y, w2 - (button_height * 6), button_height, TRUE);

	if (window && (!IsZoomed(window) || resize_fixed))
	{
		RECT rc = { 0, 0, w2, h2 + get_ref_container_height() + splitter_thickness + text_height + get_settings_bar_height() + button_height };
		AdjustWindowRect(&rc, (DWORD)GetWindowLongPtr(window, GWL_STYLE), GetMenu(window) != NULL);
		SetWindowPos(window, NULL, 0, 0, rc.right - rc.left, rc.bottom - rc.top, SWP_NOMOVE | SWP_NOZORDER | SWP_FRAMECHANGED);
	}
	InvalidateRect(window, NULL, TRUE);
	UpdateWindow(window);
}

void update_undo_redo_states()
{
	EnableWindow(hBtnUndo, history_index > 0);
	EnableWindow(hBtnRedo, history_index < (int)history.size() - 1);
}
bool push_history(unsigned char* raw_rgba, int width, int height, bool save_output = false, int batch_index = 0, const wchar_t* video_path = nullptr)
{
	int out_size = 0;
	unsigned char* png_data = nullptr;

	if (raw_rgba != nullptr)
	{
		png_data = stbi_write_png_to_mem(raw_rgba, width * 4, width, height, 4, &out_size);
		if (!png_data) return false;
	}

	reset_canvas_on_paint = true;
	unsaved_preview = false;
	while (history.size() > (size_t)(history_index + 1))
	{
		if (history.back().data != nullptr)
			free(history.back().data);
		history.pop_back();
	}

	if (history.size() >= max_history_count)
	{
		if (history[0].data != nullptr)
			free(history[0].data);
		history.erase(history.begin());
		history_index--;
	}

	// Only drop trailing empty image entries that also have no video
	if (history.size() > 0 && history.back().data == nullptr && history.back().video_path.empty())
	{
		history.pop_back();
		history_index--;
	}

	int length = GetWindowTextLength(hEdit);
	std::wstring buffer(length, L'\0');
	GetWindowText(hEdit, &buffer[0], length + 1);

	HistoryEntry entry = { png_data, out_size, width, height, buffer, video_path ? video_path : L"" };
	history.push_back(entry);
	history_index++;

	if (save_output && png_data != nullptr)
	{
		// In this case it's also saved to output/ folder as real png file
		wchar_t output_path[MAX_PATH] = {};
		_snwprintf(output_path, MAX_PATH, L"%s%s", originalWorkingDir, L"/output");
		CreateDirectory(output_path, 0);

		time_t t = std::time(nullptr);
		struct tm* tmptr;
		struct tm time_info;
		tmptr = &time_info;
		localtime_s(&time_info, &t);
		std::wstringstream ss(L"");
		ss << output_path << L"/";
		ss << std::put_time(tmptr, L"%Y-%m-%d %H-%M-%S");
		ss << " " << batch_index;
		ss << ".png";
		std::ofstream file(ss.str().c_str(), std::ios::binary | std::ios::trunc);
		if (file.is_open())
		{
			file.write((const char*)png_data, (std::streamsize)out_size);
			file.close();
		}
	}

	update_undo_redo_states();
	return true;
}
void load_history_entry()
{
	if (history_index < 0 || history_index >= (int)history.size()) return;
	unsaved_preview = false;
	reset_canvas_on_paint = true;

	clear_video_player();
	if (rgba) { free(rgba); rgba = nullptr; }
	if (rgba2) { free(rgba2); rgba2 = nullptr; }

	const HistoryEntry& entry = history[history_index];
	SetWindowText(hEdit, entry.prompt.c_str());

	if (!entry.video_path.empty())
	{
		if (entry.data != nullptr)
		{
			int w_temp, h_temp, c_temp;
			unsigned char* decoded = stbi_load_from_memory(entry.data, entry.size, &w_temp, &h_temp, &c_temp, 4);
			if (decoded)
			{
				rgba = decoded;
				w = w_temp;
				h = h_temp;
			}
		}
		// No window resize on history navigation (same as still images)
		load_video_file(entry.video_path.c_str(), false);
		// Stay paused — show history still until user hits play (images just display)
		redraw();
		update_undo_redo_states();
		return;
	}

	if (entry.data != nullptr)
	{
		int w_temp, h_temp, c_temp;
		unsigned char* decoded = stbi_load_from_memory(entry.data, entry.size, &w_temp, &h_temp, &c_temp, 4);

		if (decoded)
		{
			rgba = decoded;
			w = w_temp;
			h = h_temp;
		}
	}

	redraw();
}
void undo()
{
	if (history_index > 0) {
		history_index--;
		load_history_entry();
	}
	update_undo_redo_states();
}
void redo()
{
	if (history_index < (int)history.size() - 1) {
		history_index++;
		load_history_entry();
	}
	update_undo_redo_states();
}
static unsigned char* load_image_file(const char* filename, int* out_w, int* out_h, int* out_c)
{
	auto is_heic = [](const char* path) -> bool {
		size_t len = strlen(path);
		if (len < 5) return false;
		if (_stricmp(path + len - 5, ".heic") == 0) return true;
		if (_stricmp(path + len - 5, ".HEIC") == 0) return true;
		if (_stricmp(path + len - 5, ".heif") == 0) return true;
		if (_stricmp(path + len - 5, ".HEIF") == 0) return true;
		return false;
	};

	if (is_heic(filename))
	{
		wchar_t wpath[MAX_PATH] = {};
		MultiByteToWideChar(CP_UTF8, 0, filename, -1, wpath, MAX_PATH);
		Microsoft::WRL::ComPtr<IWICImagingFactory> factory;
		if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory))))
			return nullptr;
		Microsoft::WRL::ComPtr<IWICBitmapDecoder> decoder;
		if (FAILED(factory->CreateDecoderFromFilename(wpath, nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &decoder)))
			return nullptr;
		Microsoft::WRL::ComPtr<IWICBitmapFrameDecode> frame;
		if (FAILED(decoder->GetFrame(0, &frame)))
			return nullptr;
		Microsoft::WRL::ComPtr<IWICFormatConverter> converter;
		if (FAILED(factory->CreateFormatConverter(&converter)))
			return nullptr;
		if (FAILED(converter->Initialize(frame.Get(), GUID_WICPixelFormat32bppRGBA, WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom)))
			return nullptr;
		UINT width = 0, height = 0;
		if (FAILED(converter->GetSize(&width, &height)) || width == 0 || height == 0)
			return nullptr;
		const size_t stride = (size_t)width * 4;
		const size_t buffer_size = stride * height;
		unsigned char* pixels = (unsigned char*)malloc(buffer_size);
		if (!pixels)
			return nullptr;
		if (FAILED(converter->CopyPixels(nullptr, (UINT)stride, (UINT)buffer_size, pixels)))
		{
			free(pixels);
			return nullptr;
		}
		*out_w = (int)width;
		*out_h = (int)height;
		*out_c = 4;
		return pixels;
	}

	return stbi_load(filename, out_w, out_h, out_c, 4);
}
void load_image()
{
	wchar_t szFile[MAX_PATH] = {};
	OPENFILENAMEW ofn = {};
	ofn.lStructSize = sizeof(ofn);
	ofn.hwndOwner = window;
	ofn.lpstrFile = szFile;
	ofn.nMaxFile = sizeof(szFile) / sizeof(szFile[0]);
	ofn.lpstrFilter = L"Images & Videos\0*.png;*.jpg;*.jpeg;*.bmp;*.tga;*.heic;*.heif;*.mp4;*.avi;*.mkv;*.mov;*.webm;*.wmv;*.m4v\0Images\0*.png;*.jpg;*.jpeg;*.bmp;*.tga;*.heic;*.heif\0Videos\0*.mp4;*.avi;*.mkv;*.mov;*.webm;*.wmv;*.m4v\0All Files\0*.*\0";
	ofn.nFilterIndex = 1;
	ofn.Flags = OFN_PATHMUSTEXIST | OFN_FILEMUSTEXIST;

	if (GetOpenFileName(&ofn))
	{
		if (is_video_extension(szFile))
		{
			push_history(rgba, w, h, false, 0, szFile);
			size_t pathChars = wcslen(szFile) + 1;
			wchar_t* pathCopy = (wchar_t*)malloc(pathChars * sizeof(wchar_t));
			if (pathCopy)
			{
				wcscpy_s(pathCopy, pathChars, szFile);
				PostMessage(window, WM_APP + 1, 0, (LPARAM)pathCopy);
			}
			SetForegroundWindow(window);
			redraw();
			return;
		}

		char filename[MAX_PATH] = {};
		WideCharToMultiByte(CP_UTF8, 0, szFile, -1, filename, MAX_PATH, nullptr, nullptr);

		clear_video_player();
		if (rgba)
		{
			free(rgba);
			rgba = nullptr;
		}
		if (rgba2)
		{
			free(rgba2);
			rgba2 = nullptr;
		}
		rgba = load_image_file(filename, &w, &h, &c);

		if (rgba)
		{
			push_history(rgba, w, h);
			SetForegroundWindow(window);
			resize_window_to_image();
			redraw();
		}
	}
}
static bool get_export_pixels(const unsigned char*& out_rgba, int& out_w, int& out_h, unsigned char*& temp_owned)
{
	temp_owned = nullptr;
	if (has_video && video_frame_rgba && video_frame_w > 0 && video_frame_h > 0)
	{
		// Convert BGRA → RGBA for stb writers
		out_w = video_frame_w;
		out_h = video_frame_h;
		temp_owned = (unsigned char*)malloc((size_t)out_w * out_h * 4);
		if (!temp_owned) return false;
		for (int i = 0; i < out_w * out_h; ++i)
		{
			temp_owned[i * 4 + 0] = video_frame_rgba[i * 4 + 2];
			temp_owned[i * 4 + 1] = video_frame_rgba[i * 4 + 1];
			temp_owned[i * 4 + 2] = video_frame_rgba[i * 4 + 0];
			temp_owned[i * 4 + 3] = video_frame_rgba[i * 4 + 3] ? video_frame_rgba[i * 4 + 3] : 255;
		}
		out_rgba = temp_owned;
		return true;
	}
	if (rgba2 && disp_w > 0 && disp_h > 0)
	{
		out_rgba = rgba2;
		out_w = disp_w;
		out_h = disp_h;
		return true;
	}
	return false;
}

void save_image()
{
	const unsigned char* pixels = nullptr;
	int width = 0, height = 0;
	unsigned char* temp = nullptr;
	if (!get_export_pixels(pixels, width, height, temp))
	{
		MessageBox(window, L"No generated image to save!", L"Error", MB_ICONERROR | MB_OK);
		return;
	}

	wchar_t szFile[MAX_PATH] = {};
	OPENFILENAMEW ofn = {};
	ofn.lStructSize = sizeof(ofn);
	ofn.hwndOwner = window;
	ofn.lpstrFile = szFile;
	ofn.nMaxFile = sizeof(szFile) / sizeof(szFile[0]);

	// Default: PNG (Index 1), Supported: ICO, JPG, BMP, TGA
	ofn.lpstrFilter = L"PNG Image (*.png)\0*.png\0"
		L"ICO Icon (*.ico)\0*.ico\0"
		L"JPEG Image (*.jpg;*.jpeg)\0*.jpg;*.jpeg\0"
		L"BMP Image (*.bmp)\0*.bmp\0"
		L"TGA Image (*.tga)\0*.tga\0";
	ofn.nFilterIndex = 1;
	ofn.lpstrDefExt = L"png";
	ofn.Flags = OFN_PATHMUSTEXIST | OFN_OVERWRITEPROMPT | OFN_NOCHANGEDIR;

	if (GetSaveFileName(&ofn))
	{
		char filename[MAX_PATH] = {};
		WideCharToMultiByte(CP_UTF8, 0, szFile, -1, filename, MAX_PATH, nullptr, nullptr);

		bool success = false;

		std::string str_filename(filename);

		static auto check_extension = [](const std::string& str, const std::string& ext) {
			return str.size() >= ext.size() && str.compare(str.size() - ext.size(), ext.size(), ext) == 0;
		};

		// 1. Multi-Resolution ICO
		if (ofn.nFilterIndex == 2 || check_extension(str_filename, ".ico"))
		{
			const int targetSizes[] = { 256, 128, 64, 48, 32, 16 };

			struct IconFrame {
				int size;
				int png_len;
				unsigned char* png_bytes;
			};

			std::vector<IconFrame> frames;

			for (int size : targetSizes)
			{
				if (size > width && size > height && size != 256) continue;

				const unsigned char* srcPtr = pixels;
				std::vector<unsigned char> resized_buffer;

				if (width != size || height != size)
				{
					resized_buffer.resize(size * size * 4);
					stbir_resize_uint8_srgb(pixels, width, height, width * 4, resized_buffer.data(), size, size, size * 4, STBIR_RGBA);
					srcPtr = resized_buffer.data();
				}

				int png_len = 0;
				unsigned char* png_bytes = stbi_write_png_to_mem(srcPtr, size * 4, size, size, 4, &png_len);
				if (png_bytes)
				{
					frames.push_back({ size, png_len, png_bytes });
				}
			}

			if (!frames.empty())
			{
#pragma pack(push, 1)
				struct ICOHeader {
					uint16_t idReserved = 0;
					uint16_t idType = 1; // 1 = ICO
					uint16_t idCount;
				};

				struct ICONDIRENTRY {
					uint8_t  bWidth;
					uint8_t  bHeight;
					uint8_t  bColorCount = 0;
					uint8_t  bReserved = 0;
					uint16_t wPlanes = 1;
					uint16_t wBitCount = 32;
					uint32_t dwBytesInRes;
					uint32_t dwImageOffset;
				};
#pragma pack(pop)

				ICOHeader header;
				header.idCount = static_cast<uint16_t>(frames.size());

				uint32_t currentOffset = sizeof(ICOHeader) + static_cast<uint32_t>(frames.size() * sizeof(ICONDIRENTRY));

				std::vector<ICONDIRENTRY> entries;
				for (const auto& frame : frames)
				{
					ICONDIRENTRY entry;
					entry.bWidth = (frame.size >= 256) ? 0 : static_cast<uint8_t>(frame.size);
					entry.bHeight = (frame.size >= 256) ? 0 : static_cast<uint8_t>(frame.size);
					entry.dwBytesInRes = static_cast<uint32_t>(frame.png_len);
					entry.dwImageOffset = currentOffset;

					entries.push_back(entry);
					currentOffset += frame.png_len;
				}

				std::ofstream file(filename, std::ios::binary);
				if (file.is_open())
				{
					file.write(reinterpret_cast<const char*>(&header), sizeof(header));
					file.write(reinterpret_cast<const char*>(entries.data()), entries.size() * sizeof(ICONDIRENTRY));

					for (auto& frame : frames)
					{
						file.write(reinterpret_cast<const char*>(frame.png_bytes), frame.png_len);
					}

					success = file.good();
					file.close();
				}

				for (auto& frame : frames)
				{
					STBIW_FREE(frame.png_bytes);
				}
			}
		}
		else if (ofn.nFilterIndex == 3 || check_extension(str_filename, ".jpg") || check_extension(str_filename, ".jpeg"))
		{
			success = stbi_write_jpg(filename, width, height, 4, pixels, 90) != 0;
		}
		else if (ofn.nFilterIndex == 4 || check_extension(str_filename, ".bmp"))
		{
			success = stbi_write_bmp(filename, width, height, 4, pixels) != 0;
		}
		else if (ofn.nFilterIndex == 5 || check_extension(str_filename, ".tga"))
		{
			success = stbi_write_tga(filename, width, height, 4, pixels) != 0;
		}
		else
		{
			success = stbi_write_png(filename, width, height, 4, pixels, width * 4) != 0;
		}

		if (!success)
		{
			MessageBox(window, L"Failed to save image.", L"Error", MB_ICONERROR | MB_OK);
		}
	}
	if (temp) free(temp);
}
void copy_image()
{
	const unsigned char* pixels = nullptr;
	int draw_width = 0, draw_height = 0;
	unsigned char* temp = nullptr;
	if (!get_export_pixels(pixels, draw_width, draw_height, temp))
	{
		MessageBox(window, L"No generated image to copy!", L"Error", MB_ICONERROR | MB_OK);
		return;
	}

	size_t row_stride = (size_t)draw_width * 4;
	size_t image_size = row_stride * draw_height;
	size_t total_size = sizeof(BITMAPINFOHEADER) + image_size;

	HGLOBAL hClipboardData = GlobalAlloc(GMEM_MOVEABLE, total_size);
	if (!hClipboardData)
	{
		if (temp) free(temp);
		return;
	}

	void* pData = GlobalLock(hClipboardData);
	if (pData)
	{
		// Write standard DIB header chunk
		BITMAPINFOHEADER* pHeader = (BITMAPINFOHEADER*)pData;
		pHeader->biSize = sizeof(BITMAPINFOHEADER);
		pHeader->biWidth = draw_width;
		pHeader->biHeight = draw_height; // Positive = bottom-up DIB layout requirements
		pHeader->biPlanes = 1;
		pHeader->biBitCount = 32;
		pHeader->biCompression = BI_RGB;
		pHeader->biSizeImage = (DWORD)image_size;

		// Clipboard DIB stores pixels bottom-to-top, flip vertical rows directly into memory block
		unsigned char* pDestPixels = (unsigned char*)pData + sizeof(BITMAPINFOHEADER);
		for (int y = 0; y < draw_height; ++y)
		{
			const unsigned char* src_row = pixels + ((draw_height - 1 - y) * row_stride);
			unsigned char* dst_row = pDestPixels + (y * row_stride);

			// Reorder raw storage layer RGBA -> Clipboard BGRA channel alignment configurations
			for (int x = 0; x < draw_width; ++x)
			{
				dst_row[x * 4 + 0] = src_row[x * 4 + 2]; // B
				dst_row[x * 4 + 1] = src_row[x * 4 + 1]; // G
				dst_row[x * 4 + 2] = src_row[x * 4 + 0]; // R
				dst_row[x * 4 + 3] = src_row[x * 4 + 3]; // A
			}
		}
		GlobalUnlock(hClipboardData);

		if (OpenClipboard(window))
		{
			EmptyClipboard();
			SetClipboardData(CF_DIB, hClipboardData);
			CloseClipboard();
		}
		else
		{
			GlobalFree(hClipboardData);
		}
	}
	if (temp) free(temp);
}
void paste_image(bool is_reference = false)
{
	if (!OpenClipboard(window)) return;

	if (IsClipboardFormatAvailable(CF_HDROP))
	{
		HANDLE hDrop = GetClipboardData(CF_HDROP);
		if (hDrop)
		{
			wchar_t wfilename[MAX_PATH] = {};
			if (DragQueryFile((HDROP)hDrop, 0, wfilename, ARRAYSIZE(wfilename)) > 0)
			{
				CloseClipboard();

				if (!is_reference && is_video_extension(wfilename))
				{
					push_history(rgba, w, h, false, 0, wfilename);
					size_t pathChars = wcslen(wfilename) + 1;
					wchar_t* pathCopy = (wchar_t*)malloc(pathChars * sizeof(wchar_t));
					if (pathCopy)
					{
						wcscpy_s(pathCopy, pathChars, wfilename);
						PostMessage(window, WM_APP + 1, 0, (LPARAM)pathCopy);
					}
					return;
				}

				char filename[MAX_PATH] = {};
				WideCharToMultiByte(CP_UTF8, 0, wfilename, -1, filename, MAX_PATH, nullptr, nullptr);

				int new_w, new_h, new_c;
				unsigned char* new_rgba = load_image_file(filename, &new_w, &new_h, &new_c);

				if (new_rgba)
				{
					if (is_reference)
					{
						ReferenceImage reference_image;
						reference_image.rgba = new_rgba;
						reference_image.w = new_w;
						reference_image.h = new_h;
						reference_images.push_back(reference_image);
					}
					else
					{
						clear_video_player();
						if (rgba) free(rgba);
						if (rgba2) { free(rgba2); rgba2 = nullptr; }

						rgba = new_rgba;
						w = new_w;
						h = new_h;

						push_history(rgba, w, h);
						resize_window_to_image();
					}
					redraw();
				}
				return;
			}
		}
	}

	HANDLE hData = GetClipboardData(CF_DIB);
	if (!hData)
	{
		CloseClipboard();
		return;
	}

	BITMAPINFO* pbi = (BITMAPINFO*)GlobalLock(hData);
	if (pbi && pbi->bmiHeader.biBitCount == 32)
	{
		int width = pbi->bmiHeader.biWidth;
		int height = abs(pbi->bmiHeader.biHeight);

		// Ensure RGBA format
		unsigned char* pixels = (unsigned char*)malloc(width * height * 4);

		// Simplified extraction (assumes 32-bit DIB)
		unsigned char* src_bits = (unsigned char*)pbi + pbi->bmiHeader.biSize;
		for (int y = 0; y < height; y++)
		{
			for (int x = 0; x < width; x++)
			{
				// Clipboard DIB is BGRA
				pixels[(y * width + x) * 4 + 0] = src_bits[((height - 1 - y) * width + x) * 4 + 2]; // R
				pixels[(y * width + x) * 4 + 1] = src_bits[((height - 1 - y) * width + x) * 4 + 1]; // G
				pixels[(y * width + x) * 4 + 2] = src_bits[((height - 1 - y) * width + x) * 4 + 0]; // B
				pixels[(y * width + x) * 4 + 3] = src_bits[((height - 1 - y) * width + x) * 4 + 3]; // A
			}
		}
		GlobalUnlock(hData);

		if (is_reference)
		{
			ReferenceImage reference_image;
			reference_image.rgba = pixels;
			reference_image.w = width;
			reference_image.h = height;
			reference_images.push_back(reference_image);
		}
		else
		{
			clear_video_player();
			if (rgba) free(rgba);
			if (rgba2) { free(rgba2); rgba2 = nullptr; }

			rgba = pixels;
			w = width;
			h = height;

			push_history(rgba, w, h);
		}
		resize_window_to_image();
		redraw();
	}
	CloseClipboard();
}

// Encode the optional source and one generated clip into a single MP4.
namespace video_output {
using Microsoft::WRL::ComPtr;
constexpr int rate = 48000;
constexpr int64_t ticks = 10000000;
constexpr int fade = rate / 100; // 10 ms of PCM held back at each join

struct Movie {
	int width, height, fps;
	bool captureContext;
	ComPtr<IMFSinkWriter> writer;
	DWORD video = 0, audio = 0;
	bool sound = false;
	int64_t frames = 0, samples = 0;
	std::vector<uint8_t> last;
	std::deque<std::vector<uint8_t>> context;
	std::vector<float> tail, pending;
	std::wstring path;
	bool committed = false;

	Movie(int w, int h, int f, bool minimax) : width(w), height(h), fps(f), captureContext(minimax) {}
	~Movie() {
		writer.Reset();
		if (!committed && !path.empty()) DeleteFileW(path.c_str());
	}

	bool open(const std::wstring& file, bool withAudio) {
		if (FAILED(MFCreateSinkWriterFromURL(file.c_str(), nullptr, nullptr, &writer))) return false;
		path = file;
		sound = withAudio;
		for (bool input : {false, true}) {
			ComPtr<IMFMediaType> type;
			if (FAILED(MFCreateMediaType(&type))) return false;
			type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
			type->SetGUID(MF_MT_SUBTYPE, input ? MFVideoFormat_RGB32 : MFVideoFormat_H264);
			type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
			MFSetAttributeSize(type.Get(), MF_MT_FRAME_SIZE, width, height);
			MFSetAttributeRatio(type.Get(), MF_MT_FRAME_RATE, fps, 1);
			MFSetAttributeRatio(type.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
			if (input) type->SetUINT32(MF_MT_DEFAULT_STRIDE, width * 4);
			else type->SetUINT32(MF_MT_AVG_BITRATE, 8000000);
			if (FAILED(input ? writer->SetInputMediaType(video, type.Get(), nullptr) :
				writer->AddStream(type.Get(), &video))) return false;
		}
		if (sound) for (bool input : {false, true}) {
			ComPtr<IMFMediaType> type;
			if (FAILED(MFCreateMediaType(&type))) return false;
			type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
			type->SetGUID(MF_MT_SUBTYPE, input ? MFAudioFormat_PCM : MFAudioFormat_AAC);
			type->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2);
			type->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, rate);
			type->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
			type->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, input ? rate * 4 : 24000);
			if (input) type->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, 4);
			if (FAILED(input ? writer->SetInputMediaType(audio, type.Get(), nullptr) :
				writer->AddStream(type.Get(), &audio))) return false;
		}
		return SUCCEEDED(writer->BeginWriting());
	}

	bool write(DWORD stream, const void* data, DWORD bytes, int64_t begin, int64_t end) {
		ComPtr<IMFMediaBuffer> buffer;
		ComPtr<IMFSample> sample;
		BYTE* dst = nullptr;
		if (FAILED(MFCreateMemoryBuffer(bytes, &buffer)) || FAILED(buffer->Lock(&dst, nullptr, nullptr))) return false;
		memcpy(dst, data, bytes);
		buffer->Unlock();
		return SUCCEEDED(buffer->SetCurrentLength(bytes)) && SUCCEEDED(MFCreateSample(&sample)) &&
			SUCCEEDED(sample->AddBuffer(buffer.Get())) && SUCCEEDED(sample->SetSampleTime(begin)) &&
			SUCCEEDED(sample->SetSampleDuration(end - begin)) && SUCCEEDED(writer->WriteSample(stream, sample.Get()));
	}

	bool frame(const uint8_t* rgb) {
		std::vector<uint8_t> bgr(width * height * 4);
		for (int i = 0; i < width * height; ++i) {
			bgr[i*4] = rgb[i*3+2];
			bgr[i*4+1] = rgb[i*3+1];
			bgr[i*4+2] = rgb[i*3];
		}
		if (!write(video, bgr.data(), (DWORD)bgr.size(), frames*ticks/fps, (frames+1)*ticks/fps)) return false;
		last.assign(rgb, rgb + width*height*3);
		++frames;
		if (captureContext) {
			// Ref2VA takes 24 fps. Sample the timeline rather than keeping every high-FPS frame.
			int count = int(frames*24/fps - (frames-1)*24/fps);
			while (count-- > 0) {
				if (context.size() == 22) context.pop_front();
				context.push_back(last);
			}
		}
		return true;
	}

	bool flush(size_t count) {
		if (!count) return true;
		std::vector<int16_t> pcm(count*2);
		for (size_t i = 0; i < pcm.size(); ++i)
			pcm[i] = (int16_t)(max(-1.f, min(1.f, pending[i])) * 32767);
		const int64_t end = samples + count;
		if (!write(audio, pcm.data(), (DWORD)pcm.size()*2, samples*ticks/rate, end*ticks/rate)) return false;
		samples = end;
		pending.erase(pending.begin(), pending.begin() + pcm.size());
		return true;
	}

	// Supply exactly the samples covered by the frame just written. A skipped
	// conditioning frame provides pre-roll for the crossfade without time drift.
	template<class Read> bool soundtrack(Read read, bool join = false, int preRoll = 0) {
		if (!sound) return true;
		int n = int(frames*rate/fps - samples - pending.size()/2);
		int overlap = min((int)pending.size()/2, preRoll);
		if (join) {
			int held = (int)pending.size()/2;
			int first = overlap ? held-overlap : 0;
			for (int i = first; i < held; ++i) {
				float a = float(i-first+1)/(held-first+1);
				for (int c = 0; c < 2; ++c) {
					float next = overlap ? read(i-held, c) : 0.f;
					pending[i*2+c] += (next - pending[i*2+c])*a;
				}
			}
		}
		for (int i = 0; i < n; ++i) {
			float gain = join && !overlap ? min(1.f, float(i)/min(fade,n)) : 1.f;
			for (int c = 0; c < 2; ++c) pending.push_back(gain * read(i,c));
		}
		if (captureContext) {
			tail.insert(tail.end(), pending.end() - n*2, pending.end());
			if (tail.size() > 2*rate) tail.erase(tail.begin(), tail.end() - 2*rate);
		}
		return flush(pending.size()/2 > fade ? pending.size()/2 - fade : 0);
	}

	bool finish() {
		if (!flush(pending.size()/2) || FAILED(writer->Finalize())) return false;
		writer.Reset();
		committed = true;
		return true;
	}
};

// Independent readers let us pull just enough audio for each frame even with
// variable frame rates, audio offsets and different stream end times.
struct Track {
	ComPtr<IMFSourceReader> reader;
	DWORD stream;
	bool ended = false;
	int64_t time = 0, duration = 0;
	UINT32 channels = 0, hz = 0;
	UINT32 codedWidth = 0, codedHeight = 0, left = 0, top = 0, width = 0, height = 0;
	LONG defaultStride = 0;

	bool refresh_format() {
		ComPtr<IMFMediaType> format;
		GUID subtype = {};
		if (FAILED(reader->GetCurrentMediaType(stream, &format)) ||
			FAILED(format->GetGUID(MF_MT_SUBTYPE, &subtype))) return false;
		if (stream == MF_SOURCE_READER_FIRST_AUDIO_STREAM) {
			channels = MFGetAttributeUINT32(format.Get(), MF_MT_AUDIO_NUM_CHANNELS, 0);
			hz = MFGetAttributeUINT32(format.Get(), MF_MT_AUDIO_SAMPLES_PER_SECOND, 0);
			return subtype == MFAudioFormat_Float && channels && hz;
		}
		if (subtype != MFVideoFormat_RGB32 ||
			FAILED(MFGetAttributeSize(format.Get(), MF_MT_FRAME_SIZE, &codedWidth, &codedHeight)) ||
			!codedWidth || !codedHeight || codedWidth > LONG_MAX/4) return false;
		defaultStride = (LONG)MFGetAttributeUINT32(format.Get(), MF_MT_DEFAULT_STRIDE, -(LONG)codedWidth*4);
		// H.264 decoders can expose a padded surface after the first sample.
		// Use the full surface for stride calculations and only copy the visible area.
		left = top = 0;
		width = codedWidth;
		height = codedHeight;
		MFVideoArea area = {};
		for (const auto& key : { MF_MT_MINIMUM_DISPLAY_APERTURE, MF_MT_GEOMETRIC_APERTURE }) {
			if (FAILED(format->GetBlob(key, (UINT8*)&area, sizeof(area), nullptr))) continue;
			if (area.OffsetX.value < 0 || area.OffsetY.value < 0 || area.Area.cx <= 0 || area.Area.cy <= 0) return false;
			left = area.OffsetX.value;
			top = area.OffsetY.value;
			width = area.Area.cx;
			height = area.Area.cy;
			if (left + width > codedWidth || top + height > codedHeight) return false;
			break;
		}
		return true;
	}

	bool open(const wchar_t* file, bool video, bool& missing) {
		stream = video ? MF_SOURCE_READER_FIRST_VIDEO_STREAM : MF_SOURCE_READER_FIRST_AUDIO_STREAM;
		ComPtr<IMFAttributes> attrs;
		if (FAILED(MFCreateAttributes(&attrs, 1))) return false;
		if (video) attrs->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);
		if (FAILED(MFCreateSourceReaderFromURL(file, attrs.Get(), &reader))) return false;
		ComPtr<IMFMediaType> type;
		HRESULT hr = reader->GetNativeMediaType(stream, 0, &type);
		if (!video && hr == MF_E_INVALIDSTREAMNUMBER) {
			missing = ended = true;
			return true;
		}
		if (FAILED(hr) || FAILED(reader->SetStreamSelection(MF_SOURCE_READER_ALL_STREAMS, FALSE)) ||
			FAILED(reader->SetStreamSelection(stream, TRUE)) || FAILED(MFCreateMediaType(&type))) return false;
		type->SetGUID(MF_MT_MAJOR_TYPE, video ? MFMediaType_Video : MFMediaType_Audio);
		type->SetGUID(MF_MT_SUBTYPE, video ? MFVideoFormat_RGB32 : MFAudioFormat_Float);
		return SUCCEEDED(reader->SetCurrentMediaType(stream, nullptr, type.Get())) && refresh_format();
	}

	bool next(ComPtr<IMFMediaBuffer>& buffer) {
		while (!cancel_request.load()) {
			ComPtr<IMFSample> sample;
			DWORD flags = 0;
			if (FAILED(reader->ReadSample(stream, 0, nullptr, &flags, &time, &sample)) ||
				(flags & MF_SOURCE_READERF_ERROR)) return false;
			// A format change may arrive together with the first sample in that format.
			if ((flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) && !refresh_format()) return false;
			if (flags & MF_SOURCE_READERF_ENDOFSTREAM) {
				ended = true;
				return true;
			}
			if (!sample) continue;
			duration = 0;
			sample->GetSampleDuration(&duration);
			return SUCCEEDED(sample->ConvertToContiguousBuffer(&buffer));
		}
		return false;
	}
};

bool append_source(Movie& movie, const std::wstring& file, const std::wstring& output, bool generateAudio, int referenceFrames = 0) {
	Track v, a;
	bool silent = false;
	if (!v.open(file.c_str(), true, silent) || !a.open(file.c_str(), false, silent) ||
		(!referenceFrames && !movie.open(output, generateAudio || !silent))) return false;

	std::vector<float> packet;
	bool ok = true;
	auto read = [&](int i, int c) -> float {
		int64_t t = ((movie.frames-1)*rate/movie.fps + i)*ticks/rate;
		while (!a.ended && ok) {
			if (t < a.time) return 0;
			const UINT32 channels = a.channels;
			double position = double(t-a.time)*a.hz/ticks;
			size_t pos = (size_t)position, count = packet.size()/channels;
			if (pos < count) {
				int channel = channels == 1 ? 0 : c;
				float first = packet[pos*channels + channel];
				float second = packet[min(pos+1,count-1)*channels + channel];
				return first + (second-first)*float(position-pos);
			}
			ComPtr<IMFMediaBuffer> buffer;
			ok = a.next(buffer);
			if (!ok || a.ended) break;
			BYTE* data;
			DWORD bytes;
			ok = SUCCEEDED(buffer->Lock(&data, nullptr, &bytes));
			if (!ok) break;
			packet.assign((float*)data, (float*)data + bytes/sizeof(float));
			buffer->Unlock();
		}
		return 0;
	};

	std::vector<uint8_t> rgb, scaled(movie.width*movie.height*3);
	int64_t end = 0, origin = 0;
	bool haveFrame = false;
	while (!v.ended) {
		ComPtr<IMFMediaBuffer> buffer;
		if (!v.next(buffer)) return false;
		// Some H.264 decoders start presentation after the reorder delay.
		if (!haveFrame) origin = v.time;
		int64_t until = (v.ended ? end : v.time) - origin;
		// Sample at the end of each output interval so downsampling keeps the final pose.
		int64_t target = (until*movie.fps + (v.ended ? ticks/2 : movie.fps))/ticks;
		if (v.ended && haveFrame) target = max(target, 1LL);
		while (haveFrame && movie.frames < target) {
			// A character edit uses the source as conditioning, never as an output prefix.
			if (referenceFrames) {
				if (cancel_request.load()) return false;
				movie.context.push_back(scaled);
				++movie.frames;
				if (!silent) {
					for (int i = 0; i < rate / movie.fps; ++i)
						for (int c = 0; c < 2; ++c) movie.tail.push_back(read(i, c));
					if (!ok) return false;
				}
				if (movie.frames >= referenceFrames) return true;
				continue;
			}
			if (cancel_request.load() || !movie.frame(scaled.data()) || !movie.soundtrack(read) || !ok) return false;
		}
		if (v.ended) break;
		end = v.time + (v.duration > 0 ? v.duration : ticks/movie.fps);
		const UINT32 w = v.width, h = v.height;
		rgb.resize((size_t)w*h*3);
		ComPtr<IMF2DBuffer> plane;
		BYTE* row;
		LONG stride;
		if (SUCCEEDED(buffer.As(&plane))) {
			if (FAILED(plane->Lock2D(&row, &stride))) return false;
		} else {
			DWORD bytes;
			if (FAILED(buffer->Lock(&row, nullptr, &bytes))) return false;
			stride = v.defaultStride;
			const auto pitch = abs((int64_t)stride);
			if (pitch < v.codedWidth*4 || pitch*v.codedHeight > bytes) { buffer->Unlock(); return false; }
			if (stride < 0) row -= (v.codedHeight-1)*(int64_t)stride;
		}
		row += (int64_t)v.top*stride + v.left*4;
		for (UINT32 y = 0; y < h; ++y, row += stride) {
			for (UINT32 x = 0; x < w; ++x) {
				auto dst = rgb.data() + ((size_t)y*w+x)*3;
				dst[0] = row[x*4+2];
				dst[1] = row[x*4+1];
				dst[2] = row[x*4];
			}
		}
		if (plane) plane->Unlock2D(); else buffer->Unlock();
		if (w == movie.width && h == movie.height) scaled.swap(rgb);
		else if (!stbir_resize_uint8_srgb(rgb.data(), w, h, 0, scaled.data(), movie.width, movie.height, 0, STBIR_RGB)) return false;
		haveFrame = true;
	}
	return movie.frames > 0;
}
} // namespace video_output

void generation()
{
	static std::mutex cancelMutex;
	static sd_ctx_t* activeContext = nullptr;
	using PFN_sd_cancel_generation = decltype(&sd_cancel_generation);
	static PFN_sd_cancel_generation sd_cancel_generation = nullptr;

	if (is_generating.load())
	{
		// When entering this function while generation already running, it acts as a generation cancellation request:
		cancel_request.store(true);
		std::lock_guard lock(cancelMutex);
		if (activeContext && sd_cancel_generation)
		{
			sd_cancel_generation(activeContext, SD_CANCEL_ALL);
		}
		return;
	}

	cancel_request.store(false);
	progress_errors.clear();
	final_errors.clear();

	const std::wstring source = mode == MODE::VIDEO && has_video ? current_video_path : L"";
	const VIDEO_MODEL requestModel = video_request_model();
	const auto active_image_model = lora::image_for_mode();
	const DWORD adapters = lora::selection(mode) & lora::available(mode, active_image_model, requestModel);
	if ((adapters & lora::Face) && (!rgba || reference_images.empty()))
	{
		MessageBox(window, L"Best Face Swap needs a target on the canvas and a reference image for the new head.", L"Lora", MB_ICONINFORMATION);
		return;
	}
	if ((adapters & lora::Character) && (source.empty() || reference_images.empty()))
	{
		MessageBox(window, L"Character Swap needs a source video and a character reference image.", L"Lora", MB_ICONINFORMATION);
		return;
	}
	const bool useCanvasImage = mode == MODE::VIDEO && !has_video && rgba != nullptr;
	set_progress(L"Preparing generation");
	is_generating.store(true);
	clear_video_player();
	std::thread worker([source, active_image_model, adapters, fps = video_fps, seconds = video_seconds,
		preview_interval = preview_interval,
		canvasWidth = w2, canvasHeight = h2, video_model = requestModel, useCanvasImage, mode = mode] {
		// Restore the stopped source on cancellation or failure, including early exits.
		struct Completion {
			std::wstring video;
			~Completion() {
				set_progress({});
				cancel_request.store(false);
				if (!video.empty() && window) {
					auto copy = _wcsdup(video.c_str());
					if (copy && !PostMessage(window, WM_APP + 1, 1, (LPARAM)copy)) free(copy);
				}
				is_generating.store(false);
				if (window) PostMessage(window, WM_APP + 4, 0, 0);
			}
		} completion{source};
		redraw();

		std::string prompt;
		const int textbox_length = GetWindowTextLength(hEdit);
		if (textbox_length > 0)
		{
			std::wstring buffer(textbox_length, L'\0');
			GetWindowText(hEdit, &buffer[0], textbox_length + 1);
			int utf8len = WideCharToMultiByte(CP_UTF8, 0, buffer.c_str(), -1, nullptr, 0, nullptr, nullptr);
			prompt.resize(utf8len, '\0');
			WideCharToMultiByte(CP_UTF8, 0, buffer.c_str(), -1, prompt.data(), (int)prompt.length(), nullptr, nullptr);
			if (!prompt.empty() && prompt.back() == '\0') prompt.pop_back();
		}

		const bool useRef2VA = !source.empty() || !reference_images.empty();

		wchar_t models_path[MAX_PATH] = {};
		_snwprintf(models_path, MAX_PATH, L"%s%s", originalWorkingDir, L"/models");
		CreateDirectory(models_path, 0);

		int64_t seed = -1;
		wchar_t seed_path[MAX_PATH] = {};
		_snwprintf(seed_path, MAX_PATH, L"%s%s", originalWorkingDir, L"/seed.txt");
		std::ifstream seedfile(seed_path);
		if (seedfile.is_open())
		{
			seedfile >> seed;
			seedfile.close();
		}

		const bool use_omni = mode != MODE::VIDEO && active_image_model == IMAGE_MODEL::QWEN_IMAGE_2_1;
		const bool use_flux3 = (mode == MODE::IMAGE_GENERATE || mode == MODE::IMAGE_EDIT) && active_image_model == IMAGE_MODEL::FLUX3_KLEIN;
		const bool use_moss = (mode == MODE::IMAGE_GENERATE || mode == MODE::IMAGE_EDIT) && active_image_model == IMAGE_MODEL::MOSS_IMAGE;
		std::string negative_prompt = (use_omni || use_flux3 || use_moss) ? "" : "ugly, deformed, bad anatomy, extra limbs, poorly drawn hands, missing fingers, blurry, low quality, worst quality, text, watermark, signature, jpeg artifacts";
		wchar_t negative_prompt_path[MAX_PATH] = {};
		_snwprintf(negative_prompt_path, MAX_PATH, L"%s%s", originalWorkingDir, L"/negative_prompt.txt");
		std::ifstream negative_prompt_file(negative_prompt_path, std::ios::binary);
		if (negative_prompt_file.is_open())
		{
			std::ostringstream oss;
			oss << negative_prompt_file.rdbuf();
			std::string loaded = oss.str();
			while (!loaded.empty() && (loaded.back() == '\r' || loaded.back() == '\n'))
				loaded.pop_back();
			negative_prompt = loaded;
			negative_prompt_file.close();
		}

		bool download_failed = false;
		auto EnsureModelExists = [&](const wchar_t* url, const wchar_t* fileName, UINT64 expectedSize = 0) {
			if (cancel_request.load() || download_failed)
				return;
			std::error_code ec;
			const auto cachedSize = std::filesystem::file_size(fileName, ec);
			if (!ec && cachedSize && (!expectedSize || cachedSize == expectedSize))
				return;

			const auto filename = std::filesystem::path(fileName).filename().wstring();
			set_progress(L"Downloading model\n" + filename, -1, true);
			const std::wstring tempFileName = std::wstring(fileName) + L".tmp";
			InvalidateRect(window, NULL, TRUE);

			URL_COMPONENTS uc = {};
			uc.dwStructSize = sizeof(uc);
			wchar_t host[256]{}, path[1024]{};
			uc.lpszHostName = host;
			uc.dwHostNameLength = _countof(host);
			uc.lpszUrlPath = path;
			uc.dwUrlPathLength = _countof(path);

			bool success = false;
			DWORD statusCode = 0;
			if (WinHttpCrackUrl(url, 0, 0, &uc))
			{
				HINTERNET session = WinHttpOpen(L"MiniAI", WINHTTP_ACCESS_TYPE_NO_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
				HINTERNET connection = session ? WinHttpConnect(session, host, uc.nPort, 0) : nullptr;
				if (connection)
				{
					const DWORD flags = uc.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0;
					std::vector<char> buffer(64 * 1024);
					for (int attempt = 0; attempt < 4 && !cancel_request.load(); ++attempt)
					{
						// Resume only when we know the full size and can verify the server's range.
						UINT64 offset = std::filesystem::file_size(tempFileName, ec);
						if (ec || offset >= expectedSize) offset = 0;
						std::wstring range = L"Range: bytes=" + std::to_wstring(offset) + L"-\r\n";
						HINTERNET request = WinHttpOpenRequest(connection, L"GET", path, nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
						if (!request) break;
						statusCode = 0;
						DWORD len = sizeof(statusCode);
						if (WinHttpSendRequest(request, offset ? range.c_str() : nullptr, offset ? (DWORD)range.size() : 0, nullptr, 0, 0, 0) &&
							WinHttpReceiveResponse(request, nullptr))
						{
							WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, nullptr, &statusCode, &len, nullptr);
						}

						wchar_t header[128] = {};
						len = sizeof(header);
						UINT64 start = 0, end = 0, full = 0;
						if (statusCode == 200)
							offset = 0; // Server ignored Range. Restart instead of appending.
						else if (statusCode != 206 || !offset ||
							!WinHttpQueryHeaders(request, WINHTTP_QUERY_CONTENT_RANGE, nullptr, header, &len, nullptr) ||
							swscanf(header, L"bytes %llu-%llu/%llu", &start, &end, &full) != 3 ||
							start != offset || full != expectedSize || end != full - 1)
						{
							WinHttpCloseHandle(request);
							if (statusCode >= 400 && statusCode < 500) break;
							continue;
						}

						len = sizeof(header);
						UINT64 totalSize = expectedSize;
						if (WinHttpQueryHeaders(request, WINHTTP_QUERY_CONTENT_LENGTH, nullptr, header, &len, nullptr))
						{
							const UINT64 length = _wcstoui64(header, nullptr, 10);
							if (expectedSize && length != expectedSize - offset)
							{
								WinHttpCloseHandle(request);
								break;
							}
							totalSize = offset + length;
						}

						std::ofstream outFile(tempFileName.c_str(), std::ios::binary | (offset ? std::ios::app : std::ios::trunc));
						UINT64 totalRead = offset;
						const int download_total_MB = int(totalSize / (1024ull * 1024ull));
						int download_completed_MB = -1;
						bool reachedEOF = false;
						while (outFile && !cancel_request.load())
						{
							DWORD bytesRead = 0;
							if (!WinHttpReadData(request, buffer.data(), (DWORD)buffer.size(), &bytesRead))
								break;
							if (!bytesRead)
							{
								reachedEOF = true;
								break;
							}
							outFile.write(buffer.data(), bytesRead);
							totalRead += bytesRead;
							const int completed = int(totalRead / (1024ull * 1024ull));
							if (completed != download_completed_MB)
							{
								download_completed_MB = completed;
								const int percent = totalSize ? int(100.0 * totalRead / totalSize) : 0;
								wchar_t status[128];
								swprintf_s(status, L"Downloading model: %d%% (%d MB / %d MB)\n", percent, completed, download_total_MB);
								set_progress(status + filename, percent, true);
							}
						}
						WinHttpCloseHandle(request);
						outFile.close();
						if (!outFile || cancel_request.load()) break;
						if (reachedEOF && totalRead && (!totalSize || totalRead == totalSize) &&
							std::filesystem::file_size(tempFileName, ec) == totalRead && !ec)
						{
							success = MoveFileExW(tempFileName.c_str(), fileName, MOVEFILE_REPLACE_EXISTING) != 0;
							break;
						}
					}
					WinHttpCloseHandle(connection);
				}
				if (session) WinHttpCloseHandle(session);
			}
			if (!success)
			{
				if (!expectedSize) std::filesystem::remove(tempFileName, ec);
				if (!cancel_request.load())
				{
					download_failed = true;
					progress_errors += "Download failed or incomplete: " + std::filesystem::path(fileName).filename().string();
					if (statusCode) progress_errors += " (HTTP " + std::to_string(statusCode) + ")";
					progress_errors += ". Please retry generation.\n";
					append_error_log(progress_errors.c_str());
				}
			}
			set_progress(L"Preparing model");
			InvalidateRect(window, NULL, TRUE);
		};

		static auto rgb2rgba = [](const uint8_t* srcRGB, uint8_t* dstRGBA, int width, int height) {
			for (int i = 0; i < width * height; ++i)
			{
				dstRGBA[i * 4 + 0] = srcRGB[i * 3 + 0];
				dstRGBA[i * 4 + 1] = srcRGB[i * 3 + 1];
				dstRGBA[i * 4 + 2] = srcRGB[i * 3 + 2];
				dstRGBA[i * 4 + 3] = 255;
			}
		};
		static auto rgba2rgb = [](const uint8_t* srcRGBA, uint8_t* dstRGB, int width, int height) {
			for (int i = 0; i < width * height; ++i)
			{
				dstRGB[i * 3 + 0] = srcRGBA[i * 4 + 0];
				dstRGB[i * 3 + 1] = srcRGBA[i * 4 + 1];
				dstRGB[i * 3 + 2] = srcRGBA[i * 4 + 2];
			}
		};
		struct RefImageRGB
		{
			uint32_t width = 0;
			uint32_t height = 0;
			unsigned char* data = nullptr; // RGB (3 channels)
		};
		static auto rgba2ref = [](const unsigned char* src_rgba, int in_w, int in_h) {
			RefImageRGB ref = {};
			ref.width = (uint32_t)in_w;
			ref.height = (uint32_t)in_h;
			if (in_w > w2 || in_h > h2)
			{
				// Rescale to not be greater than display area (generation resolution) while keeping aspect
				const float src_aspect = (float)in_w / (float)in_h;
				if ((float)w2 / src_aspect <= (float)h2)
				{
					// Limited by width
					ref.width = w2;
					ref.height = (int)((float)w2 / src_aspect + 0.5f);
					if (ref.height < 1) ref.height = 1;
				}
				else
				{
					// Limited by height
					ref.height = h2;
					ref.width = (int)((float)h2 * src_aspect + 0.5f);
					if (ref.width < 1) ref.width = 1;
				}
			}
			unsigned char* resized_rgba = stbir_resize_uint8_srgb(src_rgba, in_w, in_h, 0, (unsigned char*)malloc((size_t)ref.width * ref.height * 4), ref.width, ref.height, 0, STBIR_RGBA);
			if (resized_rgba)
			{
				ref.data = (unsigned char*)malloc((size_t)ref.width * ref.height * 3);
				if (ref.data)
				{
					rgba2rgb(resized_rgba, ref.data, (int)ref.width, (int)ref.height);
				}
				free(resized_rgba);
			}
			return ref;
		};

		// Ask and MiniMax H3 small share the vision projector. FLUX.3 also uses the text encoder.
		auto ensure_qwen_vl = [&](wchar_t* path) {
			_snwprintf(path, MAX_PATH, L"%s/models/Huihui-Qwen3-VL-4B-Instruct-abliterated-Q4_K_M.gguf", originalWorkingDir);
			EnsureModelExists(L"https://huggingface.co/noctrex/Huihui-Qwen3-VL-4B-Instruct-abliterated-GGUF/resolve/main/Huihui-Qwen3-VL-4B-Instruct-abliterated-Q4_K_M.gguf?download=true", path, 2497282240ULL);
		};
		auto ensure_qwen_vision = [&](wchar_t* path) {
			_snwprintf(path, MAX_PATH, L"%s/models/mmproj-Huihui-Qwen3-VL-4B-abliterated-F16.gguf", originalWorkingDir);
			EnsureModelExists(L"https://huggingface.co/noctrex/Huihui-Qwen3-VL-4B-Instruct-abliterated-GGUF/resolve/main/mmproj-F16.gguf?download=true", path, 836180576ULL);
		};

		if (mode == MODE::ASK)
		{
			const bool has_image = rgba != nullptr || !reference_images.empty();
			const TEXT_MODEL language_model = text_model;
			auto format_prompt = [&](const std::string& images) {
				const std::string request = has_image && prompt.empty() ? "Describe the image in detail" : prompt;
				if (language_model == TEXT_MODEL::GEMMA_4)
					return "<|turn>user\n" + images + request + "<turn|>\n<|turn>model\n<|channel>thought\n<channel|>";
				return "<|im_start|>user\n" + images + request + "<|im_end|>\n<|im_start|>assistant\n";
			};

			wchar_t dll_dir[MAX_PATH] = {};
			_snwprintf(dll_dir, MAX_PATH, L"%s/lib/llama", originalWorkingDir);
			SetDllDirectory(dll_dir);

			char u8_dll_dir[MAX_PATH];
			WideCharToMultiByte(CP_UTF8, 0, dll_dir, -1, u8_dll_dir, MAX_PATH, nullptr, nullptr);

			HMODULE llama = LoadLibrary(L"llama.dll");
			if (llama == nullptr)
			{
				MessageBox(window, L"llama.dll couldn't be loaded!", L"Error!", 0);
				return;
			}
			HMODULE ggml = LoadLibrary(L"ggml.dll");
			if (ggml == nullptr)
			{
				FreeLibrary(llama);
				MessageBox(window, L"ggml.dll couldn't be loaded!", L"Error!", 0);
				return;
			}

			LINK_DLL_FUNCTION(llama_model_default_params, llama);
			LINK_DLL_FUNCTION(llama_context_default_params, llama);
			LINK_DLL_FUNCTION(llama_model_load_from_file, llama);
			LINK_DLL_FUNCTION(llama_init_from_model, llama);
			LINK_DLL_FUNCTION(llama_n_batch, llama);
			LINK_DLL_FUNCTION(llama_sampler_chain_init, llama);
			LINK_DLL_FUNCTION(llama_sampler_chain_default_params, llama);
			LINK_DLL_FUNCTION(llama_sampler_chain_add, llama);
			LINK_DLL_FUNCTION(llama_sampler_init_penalties, llama);
			LINK_DLL_FUNCTION(llama_sampler_init_greedy, llama);
			LINK_DLL_FUNCTION(llama_sampler_init_mirostat_v2, llama);
			LINK_DLL_FUNCTION(llama_sampler_init_temp, llama);
			LINK_DLL_FUNCTION(llama_sampler_init_min_p, llama);
			LINK_DLL_FUNCTION(llama_sampler_init_dist, llama);
			LINK_DLL_FUNCTION(llama_sampler_init_top_k, llama);
			LINK_DLL_FUNCTION(llama_sampler_init_top_p, llama);
			LINK_DLL_FUNCTION(llama_model_get_vocab, llama);
			LINK_DLL_FUNCTION(llama_sampler_sample, llama);
			LINK_DLL_FUNCTION(llama_vocab_is_eog, llama);
			LINK_DLL_FUNCTION(llama_vocab_eot, llama);
			LINK_DLL_FUNCTION(llama_token_to_piece, llama);
			LINK_DLL_FUNCTION(llama_batch_get_one, llama);
			LINK_DLL_FUNCTION(llama_decode, llama);
			LINK_DLL_FUNCTION(llama_sampler_free, llama);
			LINK_DLL_FUNCTION(llama_model_free, llama);
			LINK_DLL_FUNCTION(llama_free, llama);
			LINK_DLL_FUNCTION(llama_backend_free, llama);
			LINK_DLL_FUNCTION(llama_log_set, llama);
			LINK_DLL_FUNCTION(llama_get_logits_ith, llama);
			LINK_DLL_FUNCTION(llama_tokenize, llama);
			LINK_DLL_FUNCTION(llama_model_chat_template, llama);
			LINK_DLL_FUNCTION(llama_chat_apply_template, llama);

			LINK_DLL_FUNCTION(ggml_backend_load_all, ggml);
			LINK_DLL_FUNCTION(ggml_backend_load_all_from_path, ggml);
			LINK_DLL_FUNCTION(ggml_backend_load, ggml);
			LINK_DLL_FUNCTION(ggml_backend_unload, ggml);
			LINK_DLL_FUNCTION(ggml_backend_reg_count, ggml);
			LINK_DLL_FUNCTION(ggml_backend_reg_get, ggml);

			static auto llama_callback = [](enum ggml_log_level level, const char* text, void* user_data) {
				if (level >= GGML_LOG_LEVEL_ERROR)
				{
					progress_errors += text;
					append_error_log(text);
				}
				int cnt = MultiByteToWideChar(CP_UTF8, 0, text, -1, nullptr, 0);
				std::wstring wstr(cnt, 0);
				MultiByteToWideChar(CP_UTF8, 0, text, -1, wstr.data(), cnt);
				OutputDebugString(wstr.c_str());
			};
			static auto my_llama_progress_callback = [](float in_progress, void* user_data) {
				set_progress(L"Loading model", int(in_progress * 100));
				return !cancel_request.load();
			};
			std::wstring previous_response;
			auto post_description = [&](std::string result_text) {
				// text can contain leading spaces and other stuff for some reason:
				while (!result_text.empty() &&
					(
						result_text.front() == ' ' ||
						result_text.front() == '\n' ||
						result_text.front() == '-'
						)
					)
				{
					result_text.erase(result_text.begin());
				}
				// Text line endings should be Windows-like for textbox:
				size_t pos = 0;
				while ((pos = result_text.find('\n', pos)) != std::string::npos)
				{
					if (pos == 0 || result_text[pos - 1] != '\r')
					{  // Avoid turning existing \r\n into \r\r\n
						result_text.insert(pos, 1, '\r');
						pos += 2;  // Skip past the \r\n we just inserted
					}
					else
					{
						++pos;
					}
				}
				int cnt = MultiByteToWideChar(CP_UTF8, 0, result_text.c_str(), -1, nullptr, 0);
				if (cnt <= 0) return;
				std::wstring wstr(cnt, 0);
				MultiByteToWideChar(CP_UTF8, 0, result_text.c_str(), -1, wstr.data(), cnt);
				wstr.resize(cnt - 1);
				if (wstr == previous_response) return;

				// A token can split a UTF-8 character, so the last displayed character may change.
				size_t common = 0;
				while (common < previous_response.size() && common < wstr.size() &&
					previous_response[common] == wstr[common])
					++common;
				// Synchronous so the UI thread finishes using the string before it moves.
				SendMessage(window, WM_APP + 5, previous_response.empty() ? (WPARAM)-1 : previous_response.size() - common,
					(LPARAM)(wstr.c_str() + common));
				previous_response = std::move(wstr);
			};

			ggml_backend_load_all_from_path(u8_dll_dir);
			llama_log_set(llama_callback, nullptr);

			wchar_t model_path[MAX_PATH] = {};
			char u8_model_path[MAX_PATH] = {};

			if (language_model == TEXT_MODEL::QWEN_3_VL)
				ensure_qwen_vl(model_path);
			else if (language_model == TEXT_MODEL::QWEN_3_8)
			{
				_snwprintf(model_path, MAX_PATH, L"%s%s", originalWorkingDir, L"/models/Qwen3.8-27B-abliterated.Q4_K_M.gguf");
				EnsureModelExists(L"https://huggingface.co/prithivMLmods/Qwen3.8-27B-abliterated-GGUF/resolve/main/Qwen3.8-27B-abliterated.Q4_K_M.gguf?download=true", model_path);
			}
			else if (language_model == TEXT_MODEL::GEMMA_4)
			{
				_snwprintf(model_path, MAX_PATH, L"%s%s", originalWorkingDir, L"/models/Huihui-gemma-4-12B-it-abliterated.i1-IQ3_XXS.gguf");
				EnsureModelExists(L"https://huggingface.co/mradermacher/Huihui-gemma-4-12B-it-abliterated-i1-GGUF/resolve/main/Huihui-gemma-4-12B-it-abliterated.i1-IQ3_XXS.gguf?download=true", model_path);
			}

			WideCharToMultiByte(CP_UTF8, 0, model_path, -1, u8_model_path, MAX_PATH, nullptr, nullptr);

			llama_model_params model_params = llama_model_default_params();
			model_params.n_gpu_layers = (is_cpu || is_text_encode_cpu) ? 0 : -1;
			model_params.progress_callback = my_llama_progress_callback;
			ggml_backend_dev_t llama_devs[2] = { nullptr, nullptr };
			if (!is_cpu && !is_text_encode_cpu)
			{
				ggml_backend_dev_t dev = select_best_ggml_gpu_device(ggml, selected_gpu_device);
				if (dev)
				{
					llama_devs[0] = dev;
					model_params.devices = llama_devs;
				}
			}

			llama_context_params ctx_params = llama_context_default_params();
			ctx_params.n_ctx = 8192;
			if (language_model == TEXT_MODEL::GEMMA_4)
			{
				ctx_params.type_k = GGML_TYPE_Q8_0;
				ctx_params.type_v = GGML_TYPE_Q8_0;
			}
			set_progress(L"Loading model");
			llama_model* model = (download_failed || cancel_request.load()) ? nullptr : llama_model_load_from_file(u8_model_path, model_params);
			if (model && !cancel_request.load())
			{
				set_progress(L"Processing prompt");
				llama_context* ctx = llama_init_from_model(model, ctx_params);
				if (ctx && !cancel_request.load())
				{
					auto generate_completion = [&](llama_pos n_past, int n_decode_max)
					{
						set_progress(L"Generating response");
						llama_sampler* smpl = llama_sampler_chain_init(llama_sampler_chain_default_params());
						llama_sampler_chain_add(smpl, llama_sampler_init_greedy());
						llama_sampler_chain_add(smpl, llama_sampler_init_dist(seed < 0 ? LLAMA_DEFAULT_SEED : uint32_t(seed)));

						const llama_vocab* vocab = llama_model_get_vocab(model);
						std::string result_text;
						bool thinking = false;
						int n_decoded = 0;

						auto strip_think_tags = [](std::string s) {
							for (const char* tag : { "<think>", "</think>" })
							{
								size_t pos = 0;
								const size_t tag_len = strlen(tag);
								while ((pos = s.find(tag, pos)) != std::string::npos)
									s.erase(pos, tag_len);
							}
							return s;
						};
						auto append_thinking = [&](const std::string& s) {
							if (s.empty()) return;
							thinking_text += s;
							size_t para = thinking_text.rfind("\n\n");
							if (para != std::string::npos)
								thinking_text = thinking_text.substr(para + 2);
							while (!thinking_text.empty() && (thinking_text.front() == ' ' || thinking_text.front() == '\n' || thinking_text.front() == '\r'))
								thinking_text.erase(thinking_text.begin());
							InvalidateRect(window, NULL, TRUE);
						};

						while (n_past < (llama_pos)ctx_params.n_ctx && n_decoded < n_decode_max && !cancel_request.load())
						{
							llama_token new_token_id = llama_sampler_sample(smpl, ctx, -1);
							if (llama_vocab_is_eog(vocab, new_token_id) || new_token_id == llama_vocab_eot(vocab))
								break;

							char buf[256] = {};
							int n = llama_token_to_piece(vocab, new_token_id, buf, sizeof(buf), 0, true);
							if (n > 0)
							{
								std::string token_str(buf, n);
								const bool has_open = token_str.find("<think>") != std::string::npos;
								const bool has_close = token_str.find("</think>") != std::string::npos;
								const bool was_thinking = thinking;
								if (has_open) thinking = true;
								if (has_close) thinking = false;

								if (was_thinking && has_close)
								{
									size_t close = token_str.find("</think>");
									append_thinking(strip_think_tags(token_str.substr(0, close)));
									result_text += strip_think_tags(token_str.substr(close + 8));
									if (!result_text.empty())
									{
										thinking_text.clear();
										post_description(result_text);
									}
								}
								else if (thinking || has_open)
								{
									append_thinking(strip_think_tags(token_str));
								}
								else
								{
									result_text += strip_think_tags(token_str);
									thinking_text.clear();
									post_description(result_text);
								}
							}

							llama_batch one = llama_batch_get_one(&new_token_id, 1);
							if (llama_decode(ctx, one) != 0)
								break;
							n_past += 1;
							n_decoded += 1;
						}
						post_description(result_text);
						llama_sampler_free(smpl);
					};

					if (has_image)
					{
						// Image -> text generation:
						wchar_t mmproj_path[MAX_PATH] = {};
						char u8_mmproj_path[MAX_PATH] = {};

						if (language_model == TEXT_MODEL::QWEN_3_VL)
							ensure_qwen_vision(mmproj_path);
						else if (language_model == TEXT_MODEL::QWEN_3_8)
						{
							_snwprintf(mmproj_path, MAX_PATH, L"%s%s", originalWorkingDir, L"/models/Qwen3.8-27B-abliterated.mmproj-bf16.gguf");
							EnsureModelExists(L"https://huggingface.co/prithivMLmods/Qwen3.8-27B-abliterated-GGUF/resolve/main/Qwen3.8-27B-abliterated.mmproj-bf16.gguf?download=true", mmproj_path);
						}
						else if (language_model == TEXT_MODEL::GEMMA_4)
						{
							_snwprintf(mmproj_path, MAX_PATH, L"%s%s", originalWorkingDir, L"/models/mmproj-BF16-gemma-4-12B.gguf");
							EnsureModelExists(L"https://huggingface.co/unsloth/gemma-4-12B-it-GGUF/resolve/main/mmproj-BF16.gguf?download=true", mmproj_path);
						}
						WideCharToMultiByte(CP_UTF8, 0, mmproj_path, -1, u8_mmproj_path, MAX_PATH, nullptr, nullptr);

						HMODULE mtmd = LoadLibrary(L"mtmd.dll");
						if (mtmd == nullptr)
						{
							llama_free(ctx);
							llama_model_free(model);
							llama_backend_free();
							FreeLibrary(llama);
							FreeLibrary(ggml);
							MessageBox(window, L"mtmd.dll couldn't be loaded!", L"Error!", 0);
							return;
						}

						LINK_DLL_FUNCTION(mtmd_context_params_default, mtmd);
						LINK_DLL_FUNCTION(mtmd_init_from_file, mtmd);
						LINK_DLL_FUNCTION(mtmd_bitmap_init, mtmd);
						LINK_DLL_FUNCTION(mtmd_default_marker, mtmd);
						LINK_DLL_FUNCTION(mtmd_input_chunks_init, mtmd);
						LINK_DLL_FUNCTION(mtmd_tokenize, mtmd);
						LINK_DLL_FUNCTION(mtmd_helper_eval_chunks, mtmd);
						LINK_DLL_FUNCTION(mtmd_helper_get_n_tokens, mtmd);
						LINK_DLL_FUNCTION(mtmd_input_chunks_free, mtmd);
						LINK_DLL_FUNCTION(mtmd_bitmap_free, mtmd);
						LINK_DLL_FUNCTION(mtmd_free, mtmd);
						LINK_DLL_FUNCTION(mtmd_log_set, mtmd);

						mtmd_log_set(llama_callback, nullptr);

						mtmd_context_params mtmd_params = mtmd_context_params_default();
						mtmd_params.use_gpu = !is_cpu && !is_text_encode_cpu;
						mtmd_params.progress_callback = [](float fraction, void*) {
							set_progress(L"Loading vision model", int(fraction * 100));
							return !cancel_request.load();
						};
						mtmd_params.image_min_tokens = -1;

						set_progress(L"Loading vision model");
						mtmd_context* ctx_mtmd = (download_failed || cancel_request.load()) ? nullptr : mtmd_init_from_file(u8_mmproj_path, model, mtmd_params);
						if (ctx_mtmd != nullptr && !cancel_request.load())
						{
							std::vector<unsigned char*> datas;
							set_progress(L"Processing images and prompt");
							std::vector<const mtmd_bitmap*> bitmaps;
							if (rgba)
							{
								unsigned char* rgb = (unsigned char*)malloc(w * h * 3);
								rgba2rgb(rgba, rgb, w, h);
								bitmaps.emplace_back(mtmd_bitmap_init(w, h, rgb));
								datas.push_back(rgb);
							}
							for (const auto& rimg : reference_images)
							{
								if (rimg.rgba && rimg.w > 0 && rimg.h > 0)
								{
									unsigned char* rgb = (unsigned char*)malloc(rimg.w * rimg.h * 3);
									rgba2rgb(rimg.rgba, rgb, rimg.w, rimg.h);
									bitmaps.emplace_back(mtmd_bitmap_init(rimg.w, rimg.h, rgb));
									datas.push_back(rgb);
								}
							}

							std::string images;
							for (size_t i = 0; i < bitmaps.size(); ++i)
								images += mtmd_default_marker();
							const std::string llama_prompt = format_prompt(images);

							mtmd_input_text input_text = {};
							input_text.text = llama_prompt.c_str();
							input_text.text_len = llama_prompt.length();
							input_text.add_special = true;
							input_text.parse_special = true;

							mtmd_input_chunks* chunks = mtmd_input_chunks_init();

							if (mtmd_tokenize(ctx_mtmd, chunks, &input_text, bitmaps.data(), bitmaps.size()) == 0)
							{
								llama_pos n_past = 0;
								if (mtmd_helper_get_n_tokens(chunks) >= ctx_params.n_ctx)
									progress_errors += "The prompt and images exceed the text model context window.\n";
								else if (mtmd_helper_eval_chunks(ctx_mtmd, ctx, chunks, n_past, 0, (int)llama_n_batch(ctx), true, &n_past) == 0)
								{
									generate_completion(n_past, 1024);
								}
							}
							mtmd_input_chunks_free(chunks);
							for (auto& x : bitmaps)
							{
								mtmd_bitmap_free((mtmd_bitmap*)x);
							}
							for (auto& x : datas)
							{
								free(x);
							}
						}
						mtmd_free(ctx_mtmd);
						FreeLibrary(mtmd);
					}
					else
					{
						// Text -> text generation
						const std::string llama_prompt = format_prompt({});

						const llama_vocab* vocab = llama_model_get_vocab(model);

						int n_prompt_tokens = -llama_tokenize(vocab, llama_prompt.c_str(), (int32_t)llama_prompt.length(), NULL, 0, true, true);
						if (n_prompt_tokens > 0 && n_prompt_tokens < (int)ctx_params.n_ctx)
						{
							std::vector<llama_token> prompt_tokens(n_prompt_tokens);
							if (llama_tokenize(vocab, llama_prompt.c_str(), (int32_t)llama_prompt.size(), prompt_tokens.data(), n_prompt_tokens, true, true) == n_prompt_tokens)
							{
								int past = 0;
								while (past < n_prompt_tokens && !cancel_request.load())
								{
									const int count = (std::min)(n_prompt_tokens - past, (int)llama_n_batch(ctx));
									llama_batch batch = llama_batch_get_one(prompt_tokens.data() + past, count);
									if (llama_decode(ctx, batch) != 0) break;
									past += count;
								}
								if (past == n_prompt_tokens) generate_completion(past, 1024);
							}
						}
						else progress_errors += "Prompt exceeds the text model context window.\n";
					}
				}
				if (ctx) llama_free(ctx);
			}
			final_errors = progress_errors;
			thinking_text.clear();

			if (model) llama_model_free(model);
			llama_backend_free();

			while (true)
			{
				size_t n = ggml_backend_reg_count();
				if (n == 0) break;
				ggml_backend_reg_t reg = ggml_backend_reg_get(n - 1);
				if (reg)
				{
					ggml_backend_unload(reg);
				}
			}

			FreeLibrary(llama);
			FreeLibrary(ggml);
		}
		else
		{
			// Use stable diffusion library for image/video generation:

			// Save prompt.txt:
			std::ofstream prompt_file(promptPath, std::ios::binary); // binary because text mode inserts newlines
			if (prompt_file.is_open())
			{
				prompt_file << prompt;
				prompt_file.close();
			}

			wchar_t dll_dir[MAX_PATH] = {};
			_snwprintf(dll_dir, MAX_PATH, L"%s/lib/stable-diffusion", originalWorkingDir);
			SetDllDirectory(dll_dir);

			HMODULE stable_diffusion = LoadLibrary(L"stable-diffusion.dll");
			if (stable_diffusion == nullptr)
			{
				MessageBox(window, L"stable_diffusion.dll couldn't be loaded!", L"Error!", 0);
				return;
			}
			HMODULE ggml = LoadLibrary(L"ggml.dll");
			if (ggml == nullptr)
			{
				FreeLibrary(stable_diffusion);
				MessageBox(window, L"ggml.dll couldn't be loaded!", L"Error!", 0);
				return;
			}

			LINK_DLL_FUNCTION(sd_ctx_opt_create, stable_diffusion);
			LINK_DLL_FUNCTION(sd_img_gen_opt_create, stable_diffusion);
			LINK_DLL_FUNCTION(sd_vid_gen_opt_create, stable_diffusion);
			LINK_DLL_FUNCTION(sd_opt_set_videos, stable_diffusion);
			LINK_DLL_FUNCTION(sd_tensor_create_from_chunks, stable_diffusion);
			LINK_DLL_FUNCTION(sd_ctx_get_video_frame_count, stable_diffusion);
			LINK_DLL_FUNCTION(sd_opt_free, stable_diffusion);
			LINK_DLL_FUNCTION(sd_opt_set_bool, stable_diffusion);
			LINK_DLL_FUNCTION(sd_opt_set_int, stable_diffusion);
			LINK_DLL_FUNCTION(sd_opt_set_float, stable_diffusion);
			LINK_DLL_FUNCTION(sd_opt_set_string, stable_diffusion);
			LINK_DLL_FUNCTION(sd_opt_set_tensor, stable_diffusion);
			LINK_DLL_FUNCTION(sd_opt_set_tensors, stable_diffusion);
			LINK_DLL_FUNCTION(sd_opt_set_floats, stable_diffusion);
			LINK_DLL_FUNCTION(sd_opt_set_loras, stable_diffusion);
			LINK_DLL_FUNCTION(sd_tensor_create, stable_diffusion);
			LINK_DLL_FUNCTION(sd_tensor_free, stable_diffusion);
			LINK_DLL_FUNCTION(sd_tensor_rank, stable_diffusion);
			LINK_DLL_FUNCTION(sd_tensor_dim, stable_diffusion);
			LINK_DLL_FUNCTION(sd_tensor_data, stable_diffusion);
			LINK_DLL_FUNCTION(sd_ctx_create, stable_diffusion);
			LINK_DLL_FUNCTION(sd_ctx_free, stable_diffusion);
			LINK_DLL_FUNCTION(sd_generate_image, stable_diffusion);
			LINK_DLL_FUNCTION(sd_generate_video, stable_diffusion);
			LINK_DLL_FUNCTION(sd_result_get_image_count, stable_diffusion);
			LINK_DLL_FUNCTION(sd_result_get_image, stable_diffusion);
			LINK_DLL_FUNCTION(sd_result_get_audio, stable_diffusion);
			LINK_DLL_FUNCTION(sd_result_get_fps, stable_diffusion);
			LINK_DLL_FUNCTION(sd_result_free, stable_diffusion);
			LINK_DLL_FUNCTION(sd_set_log_callback, stable_diffusion);
			LINK_DLL_FUNCTION(sd_ctx_set_progress_callback, stable_diffusion);
			LINK_DLL_FUNCTION(sd_get_last_error, stable_diffusion);
			sd_cancel_generation = (PFN_sd_cancel_generation)GetProcAddress(stable_diffusion, "sd_cancel_generation");

			LINK_DLL_FUNCTION(ggml_backend_load_all, ggml);
			LINK_DLL_FUNCTION(ggml_backend_load_all_from_path, ggml);
			LINK_DLL_FUNCTION(ggml_backend_load, ggml);
			LINK_DLL_FUNCTION(ggml_backend_unload, ggml);
			LINK_DLL_FUNCTION(ggml_backend_reg_count, ggml);
			LINK_DLL_FUNCTION(ggml_backend_reg_get, ggml);

			char u8_dll_dir[MAX_PATH];
			WideCharToMultiByte(CP_UTF8, 0, dll_dir, -1, u8_dll_dir, MAX_PATH, nullptr, nullptr);
			ggml_backend_load_all_from_path(u8_dll_dir);

			static auto sd_log = [](enum sd_log_level_t level, const char* text, void* data) {
				if (!text || level == SD_LOG_DEBUG || level == SD_LOG_VERBOSE)
					return;
				if (level == SD_LOG_ERROR)
				{
					static std::mutex error_mutex;
					std::lock_guard lock(error_mutex);
					progress_errors += text;
					append_error_log(text);
					if (window) InvalidateRect(window, NULL, FALSE);
				}
				int cnt = MultiByteToWideChar(CP_UTF8, 0, text, -1, nullptr, 0);
				if (cnt > 0)
				{
					std::wstring wstr(cnt, 0);
					MultiByteToWideChar(CP_UTF8, 0, text, -1, wstr.data(), cnt);
					OutputDebugString(wstr.c_str());
				}
			};
			struct SDProgressCtx {
				PFN_sd_tensor_rank tensor_rank;
				PFN_sd_tensor_dim tensor_dim;
				PFN_sd_tensor_data tensor_data;
			};
			SDProgressCtx prog_ctx = { sd_tensor_rank, sd_tensor_dim, sd_tensor_data };
			static auto sd_progress_cb = [](const sd_generation_progress_t* p, void* data) {
				if (!p)
					return;
				report_sd_progress(*p);
				if (p->stage && strcmp(p->stage, "sampling") == 0 && p->stage_data != nullptr && data != nullptr)
				{
					const SDProgressCtx* pctx = (const SDProgressCtx*)data;
					const sd_sampling_progress_t* sp = (const sd_sampling_progress_t*)p->stage_data;
					if (sp->denoised.frame_count > 0 && sp->denoised.frames != nullptr)
					{
						const sd_tensor_t* frame = sp->denoised.frames[sp->denoised.frame_count - 1];
						if (frame != nullptr && pctx->tensor_rank(frame) >= 3)
						{
							const int64_t fc = pctx->tensor_dim(frame, 0);
							const int64_t fw = pctx->tensor_dim(frame, 1);
							const int64_t fh = pctx->tensor_dim(frame, 2);
							const uint8_t* fdata = (const uint8_t*)pctx->tensor_data(frame);
							if (fdata && (fc == 3 || fc == 4) && fw > 0 && fh > 0)
							{
								EnterCriticalSection(&image_cs);
								w = (int)fw;
								h = (int)fh;
								if (rgba)
								{
									free(rgba);
									rgba = nullptr;
								}
								rgba = (unsigned char*)malloc((size_t)w * h * 4);
								if (rgba)
								{
									unsaved_preview = true;
									if (fc == 4)
										memcpy(rgba, fdata, (size_t)w * h * 4);
									else
										rgb2rgba(fdata, rgba, w, h);
								}
								LeaveCriticalSection(&image_cs);
								if (window) PostMessage(window, WM_APP + 4, 0, 0);
							}
						}
					}
				}
			};

			// An output thread keeps the diffusion DLL and its incompatible ggml.dll loaded between requests.
			sd_set_log_callback(sd_log, nullptr, false);

			wchar_t vae_path[MAX_PATH] = {};
			wchar_t audio_vae_path[MAX_PATH] = {};
			wchar_t text_encoder_path[MAX_PATH] = {};
			wchar_t diffusion_model_path[MAX_PATH] = {};
			std::deque<std::string> lora_paths;
			std::vector<sd_lora_t> loras;
			auto add_lora = [&](const wchar_t* repo, const wchar_t* file, UINT64 bytes, float strength, bool bundled = false) {
				auto dir = std::filesystem::path(models_path);
				if (!bundled) dir = dir / L"loras" / repo;
				std::error_code ec;
				std::filesystem::create_directories(dir, ec);
				if (ec) {
					download_failed = true;
					progress_errors += "Could not create the LoRA directory.\n";
					return;
				}
				const auto path = dir / file;
				const std::wstring url = std::wstring(L"https://huggingface.co/") + repo + L"/resolve/main/" + file + L"?download=true";
				EnsureModelExists(url.c_str(), path.c_str(), bytes);
				if (download_failed || cancel_request.load()) return;
				auto utf8 = path.u8string();
				lora_paths.emplace_back(utf8.begin(), utf8.end());
				loras.push_back({ false, strength, lora_paths.back().c_str() });
			};
			wchar_t llm_vision_model_path[MAX_PATH] = {};
			wchar_t embeddings_connectors_path[MAX_PATH] = {};
			wchar_t tokenizer_path[MAX_PATH] = {};

			if (mode == MODE::VIDEO)
			{
				if (video_model == VIDEO_MODEL::LTX_2_5)
				{
					// LTX 2.5 (22B distilled 8-step + LTX Gemma 4 12B with integrated projection + conv video VAE)
					_snwprintf(vae_path, MAX_PATH, L"%s%s", originalWorkingDir, L"/models/ltx-2.5-video-vae-conv-bf16.safetensors");
					_snwprintf(audio_vae_path, MAX_PATH, L"%s%s", originalWorkingDir, L"/models/ltx-2.5-audio-vae-bf16.safetensors");
					_snwprintf(text_encoder_path, MAX_PATH, L"%s%s", originalWorkingDir, L"/models/LTX-2.5-gemma4-12b-text-encoder-Q4_K_M.gguf");
					_snwprintf(diffusion_model_path, MAX_PATH, L"%s%s", originalWorkingDir, L"/models/ltx-2.5-22b-distilled-Q3_K_M.gguf");

					EnsureModelExists(L"https://huggingface.co/unsloth/LTX-2.5-GGUF/resolve/main/vae/ltx-2.5-video-vae-conv-bf16.safetensors?download=true", vae_path, 1452269922ULL);
					EnsureModelExists(L"https://huggingface.co/unsloth/LTX-2.5-GGUF/resolve/main/vae/ltx-2.5-audio-vae-bf16.safetensors?download=true", audio_vae_path, 364866540ULL);
					EnsureModelExists(L"https://huggingface.co/Rootport/Nz-Gemma4-12B-LTX25/resolve/main/TextEncoder/LTX-2.5-gemma4-12b-text-encoder-Q4_K_M.gguf?download=true", text_encoder_path, 9231374624ULL);
					EnsureModelExists(L"https://huggingface.co/unsloth/LTX-2.5-GGUF/resolve/main/distilled/ltx-2.5-22b-distilled-Q3_K_M.gguf?download=true", diffusion_model_path, 11298283904ULL);
				}
				else if (video_model == VIDEO_MODEL::MINIMAX_H3)
				{
					// Minimax H3 (HyperFlow H3 Flash 14B 8-step distilled + Abliterated Qwen3-VL-4B ClipProj v3.1 + Sol-H3-VAE INT8 for 8GB GPU)
					_snwprintf(vae_path, MAX_PATH, L"%s%s", originalWorkingDir, L"/models/minimax_h3_sol_vae_int8_convrot.safetensors");
					_snwprintf(audio_vae_path, MAX_PATH, L"%s%s", originalWorkingDir, L"/models/minimax_h3_audio_vae_fp32.safetensors");
					_snwprintf(embeddings_connectors_path, MAX_PATH, L"%s%s", originalWorkingDir, L"/models/mmh3-4b-ClipProj-v3.1-mlp.safetensors");

					EnsureModelExists(L"https://huggingface.co/Comfy-Org/MiniMax-H3/resolve/main/vae/minimax_h3_sol_vae_int8_convrot.safetensors?download=true", vae_path);
					EnsureModelExists(L"https://huggingface.co/Comfy-Org/MiniMax-H3/resolve/main/vae/minimax_h3_audio_vae_fp32.safetensors?download=true", audio_vae_path);
					ensure_qwen_vl(text_encoder_path);
					EnsureModelExists(L"https://huggingface.co/NicoLab28/ClipProj-MiniMax-H3/resolve/main/mmh3-4b-ClipProj-v3.1-mlp.safetensors?download=true", embeddings_connectors_path);
					if (useCanvasImage || useRef2VA)
					{
						// Both I2V (init_image) and Ref2VA (ref_images) feed image frames through the Qwen3-VL vision tower
						ensure_qwen_vision(llm_vision_model_path);
					}
					// HyperFlow Flash removes blocks and factorizes layers targeted by standard H3 LoRAs.
					if (adapters)
					{
						const wchar_t* file = useRef2VA ? L"minimax_h3_ref2va_pruned-Q3_K.gguf" : L"minimax_h3_fl2va_pruned-Q3_K.gguf";
						_snwprintf(diffusion_model_path, MAX_PATH, L"%s/models/%s", originalWorkingDir, file);
						const auto url = std::wstring(L"https://huggingface.co/unsloth/MiniMax-H3-GGUF/resolve/main/") + file + L"?download=true";
						EnsureModelExists(url.c_str(), diffusion_model_path, useRef2VA ? 8716105824ULL : 8759328864ULL);
					}
					else if (!useRef2VA)
					{
						_snwprintf(diffusion_model_path, MAX_PATH, L"%s%s", originalWorkingDir, L"/models/minimax_h3_fl2va_hyperflow_flash_14b-Q3_K_M.gguf");
						EnsureModelExists(L"https://huggingface.co/VideoRebirthAI/hyperflow-h3-flash/resolve/main/fl2va_gguf/minimax_h3_fl2va_hyperflow_flash_14b-Q3_K_M.gguf?download=true", diffusion_model_path);
					}
					else
					{
						_snwprintf(diffusion_model_path, MAX_PATH, L"%s%s", originalWorkingDir, L"/models/minimax_h3_ref2va_hyperflow_flash_14b-Q3_K_M.gguf");
						EnsureModelExists(L"https://huggingface.co/VideoRebirthAI/hyperflow-h3-flash/resolve/main/ref2va_gguf/minimax_h3_ref2va_hyperflow_flash_14b-Q3_K_M.gguf?download=true", diffusion_model_path);
					}
				}
			}
			else if (active_image_model == IMAGE_MODEL::FLUX2_KLEIN_9B)
			{
				// Flux 2 Klein 9B
				_snwprintf(vae_path, MAX_PATH, L"%s%s", originalWorkingDir, L"/models/flux2-vae.safetensors");
				_snwprintf(text_encoder_path, MAX_PATH, L"%s%s", originalWorkingDir, L"/models/Qwen3-8B-Q4_K_M.gguf");
				_snwprintf(diffusion_model_path, MAX_PATH, L"%s%s", originalWorkingDir, L"/models/flux-2-klein-9b-Q4_K_M.gguf");

				EnsureModelExists(L"https://huggingface.co/Comfy-Org/flux2-dev/resolve/main/split_files/vae/flux2-vae.safetensors?download=true", vae_path);
				EnsureModelExists(L"https://huggingface.co/Qwen/Qwen3-8B-GGUF/resolve/main/Qwen3-8B-Q4_K_M.gguf?download=true", text_encoder_path);
				EnsureModelExists(L"https://huggingface.co/unsloth/FLUX.2-klein-9B-GGUF/resolve/main/flux-2-klein-9b-Q4_K_M.gguf?download=true", diffusion_model_path);
			}
			else if (use_flux3)
			{
				_snwprintf(vae_path, MAX_PATH, L"%s%s", originalWorkingDir, L"/models/flux2-vae.safetensors");
				_snwprintf(diffusion_model_path, MAX_PATH, L"%s%s", originalWorkingDir, L"/models/flux3_image_klein_sd-Q4_K_M.gguf");

				EnsureModelExists(L"https://huggingface.co/Comfy-Org/flux2-dev/resolve/main/split_files/vae/flux2-vae.safetensors?download=true", vae_path, 336213556ULL);
				ensure_qwen_vl(text_encoder_path);
				EnsureModelExists(L"https://huggingface.co/akhaliq/flux-3-image-klein-sd-gguf/resolve/main/flux3_image_klein_sd-Q4_K_M.gguf?download=true", diffusion_model_path, 3269858080ULL);
			}
			else if (use_omni)
			{
				_snwprintf(vae_path, MAX_PATH, L"%s%s", originalWorkingDir, L"/models/qwen_image_2.1_vae_bf16.safetensors");
				_snwprintf(text_encoder_path, MAX_PATH, L"%s%s", originalWorkingDir, L"/models/Qwen3VL-8B-Instruct-Q4_K_M.gguf");
				_snwprintf(diffusion_model_path, MAX_PATH, L"%s%s", originalWorkingDir, L"/models/qwen-image-2.1-step90000-Q4_K_M.gguf");

				EnsureModelExists(L"https://huggingface.co/Comfy-Org/Qwen-Image-2.1/resolve/main/vae/qwen_image_2.1_vae_bf16.safetensors?download=true", vae_path, 675509688ULL);
				EnsureModelExists(L"https://huggingface.co/Qwen/Qwen3-VL-8B-Instruct-GGUF/resolve/main/Qwen3VL-8B-Instruct-Q4_K_M.gguf?download=true", text_encoder_path, 5027784800ULL);
				EnsureModelExists(L"https://huggingface.co/chatrlabs/Qwen-Image-2.1-Uncensored-Omni-Quantized/resolve/main/qwen-image-2.1-step90000-Q4_K_M.gguf?download=true", diffusion_model_path, 4474346272ULL);
				add_lora(L"chatrlabs/Qwen-Image-2.1-Uncensored-Omni-LoRA-v0.1",
					L"chatrlabs-omni-turbo-8step-fp32.safetensors", 671148320ULL, 1.0f, true);

				if (mode == MODE::IMAGE_EDIT)
				{
					_snwprintf(llm_vision_model_path, MAX_PATH, L"%s%s", originalWorkingDir, L"/models/mmproj-Qwen3VL-8B-Instruct-F16.gguf");
					EnsureModelExists(L"https://huggingface.co/Qwen/Qwen3-VL-8B-Instruct-GGUF/resolve/main/mmproj-Qwen3VL-8B-Instruct-F16.gguf?download=true", llm_vision_model_path, 1159029824ULL);
				}
			}
			else if (active_image_model == IMAGE_MODEL::Z_IMAGE_TURBO)
			{
				// Z-image Turbo
				_snwprintf(vae_path, MAX_PATH, L"%s%s", originalWorkingDir, L"/models/ae.safetensors");
				_snwprintf(text_encoder_path, MAX_PATH, L"%s%s", originalWorkingDir, L"/models/Qwen3-4B-Instruct-2507-Q4_K_M.gguf");
				_snwprintf(diffusion_model_path, MAX_PATH, L"%s%s", originalWorkingDir, L"/models/z_image_turbo-Q4_K.gguf");

				EnsureModelExists(L"https://huggingface.co/Comfy-Org/z_image_turbo/resolve/main/split_files/vae/ae.safetensors?download=true", vae_path);
				EnsureModelExists(L"https://huggingface.co/unsloth/Qwen3-4B-Instruct-2507-GGUF/resolve/main/Qwen3-4B-Instruct-2507-Q4_K_M.gguf?download=true", text_encoder_path);
				EnsureModelExists(L"https://huggingface.co/leejet/Z-Image-Turbo-GGUF/resolve/main/z_image_turbo-Q4_K.gguf?download=true", diffusion_model_path);
			}
			else if (use_moss)
			{
				// MOSS-Image (SFT Q4_K_M DiT + Heretic abliterated Qwen3.5-9B text encoder + FLUX.2 VAE)
				_snwprintf(vae_path, MAX_PATH, L"%s%s", originalWorkingDir, L"/models/flux2-vae.safetensors");
				_snwprintf(text_encoder_path, MAX_PATH, L"%s%s", originalWorkingDir, L"/models/MOSS-Image-Text-Encoder-Heretic.Q4_K_M.gguf");
				_snwprintf(tokenizer_path, MAX_PATH, L"%s%s", originalWorkingDir, L"/models/tokenizer_qwen3.5.json");
				_snwprintf(diffusion_model_path, MAX_PATH, L"%s%s", originalWorkingDir, L"/models/MOSS-Image-SFT-Q4_K_M.gguf");

				EnsureModelExists(L"https://huggingface.co/Comfy-Org/flux2-dev/resolve/main/split_files/vae/flux2-vae.safetensors?download=true", vae_path, 336213556ULL);
				EnsureModelExists(L"https://huggingface.co/mradermacher/MOSS-Image-Text-Encoder-Heretic-GGUF/resolve/main/MOSS-Image-Text-Encoder-Heretic.Q4_K_M.gguf?download=true", text_encoder_path, 5780091296ULL);
				EnsureModelExists(L"https://huggingface.co/OpenMOSS-Team/MOSS-Image-Base/resolve/main/tokenizer/tokenizer.json?download=true", tokenizer_path, 19989325ULL);
				EnsureModelExists(L"https://huggingface.co/unsloth/MOSS-Image-SFT-GGUF/resolve/main/MOSS-Image-SFT-Q4_K_M.gguf?download=true", diffusion_model_path, 3199422624ULL);
				if (mode == MODE::IMAGE_EDIT)
				{
					_snwprintf(llm_vision_model_path, MAX_PATH, L"%s%s", originalWorkingDir, L"/models/MOSS-Image-Text-Encoder-Heretic.mmproj-f16.gguf");
					EnsureModelExists(L"https://huggingface.co/mradermacher/MOSS-Image-Text-Encoder-Heretic-GGUF/resolve/main/MOSS-Image-Text-Encoder-Heretic.mmproj-f16.gguf?download=true", llm_vision_model_path, 918165920ULL);
					add_lora(L"akhaliq/MOSS-Image-Edit-HQ",
						L"armV5-moss-edit-lora.safetensors", 495529280ULL, 1.0f, true);
				}
				else
				{
					add_lora(L"akhaliq/MOSS-Image-SFT-4-steps",
						L"moss_image_sft_4step_v2.0.safetensors", 1189176752ULL, 1.0f, true);
				}
			}

			char u8_vae_path[MAX_PATH] = {};
			char u8_audio_vae_path[MAX_PATH] = {};
			char u8_text_encoder_path[MAX_PATH] = {};
			char u8_diffusion_model_path[MAX_PATH] = {};
			char u8_llm_vision_model_path[MAX_PATH] = {};
			char u8_embeddings_connectors_path[MAX_PATH] = {};
			char u8_tokenizer_path[MAX_PATH] = {};

			WideCharToMultiByte(CP_UTF8, 0, vae_path, -1, u8_vae_path, MAX_PATH, nullptr, nullptr);
			WideCharToMultiByte(CP_UTF8, 0, audio_vae_path, -1, u8_audio_vae_path, MAX_PATH, nullptr, nullptr);
			WideCharToMultiByte(CP_UTF8, 0, text_encoder_path, -1, u8_text_encoder_path, MAX_PATH, nullptr, nullptr);
			WideCharToMultiByte(CP_UTF8, 0, diffusion_model_path, -1, u8_diffusion_model_path, MAX_PATH, nullptr, nullptr);
			WideCharToMultiByte(CP_UTF8, 0, llm_vision_model_path, -1, u8_llm_vision_model_path, MAX_PATH, nullptr, nullptr);
			WideCharToMultiByte(CP_UTF8, 0, embeddings_connectors_path, -1, u8_embeddings_connectors_path, MAX_PATH, nullptr, nullptr);
			WideCharToMultiByte(CP_UTF8, 0, tokenizer_path, -1, u8_tokenizer_path, MAX_PATH, nullptr, nullptr);

			for (const auto& preset : lora::presets)
			{
				if (!(adapters & preset.bit)) continue;
				const bool ref = useRef2VA && preset.ref_file;
				add_lora(preset.repo, ref ? preset.ref_file : preset.file,
					ref ? preset.ref_bytes : preset.bytes, preset.strength);
			}
			// Keep the editable prompt and prompt.txt free of automatic triggers.
			lora::apply_triggers(adapters, prompt);
			sd_ctx_opt_t* ctx_opt = sd_ctx_opt_create();
			if (u8_vae_path[0]) sd_opt_set_string(ctx_opt, "vae_path", u8_vae_path);
			if (u8_audio_vae_path[0]) sd_opt_set_string(ctx_opt, "audio_vae_path", u8_audio_vae_path);
			if (u8_text_encoder_path[0]) sd_opt_set_string(ctx_opt, "llm_path", u8_text_encoder_path);
			if (u8_diffusion_model_path[0]) sd_opt_set_string(ctx_opt, "diffusion_model_path", u8_diffusion_model_path);
			if (u8_llm_vision_model_path[0]) sd_opt_set_string(ctx_opt, "llm_vision_path", u8_llm_vision_model_path);
			if (u8_embeddings_connectors_path[0]) sd_opt_set_string(ctx_opt, "embeddings_connectors_path", u8_embeddings_connectors_path);
			if (u8_tokenizer_path[0]) sd_opt_set_string(ctx_opt, "tokenizer", u8_tokenizer_path);
			sd_opt_set_string(ctx_opt, "wtype", "auto");
			sd_opt_set_int(ctx_opt, "n_threads", -1);
			sd_opt_set_string(ctx_opt, "rng_type", "std_default");
			sd_opt_set_bool(ctx_opt, "run_once", true);
			if (!loras.empty())
				sd_opt_set_string(ctx_opt, "lora_apply_mode", "at_runtime");

			const bool is_minimax_video = (mode == MODE::VIDEO && video_model == VIDEO_MODEL::MINIMAX_H3);
			// Backend selection belongs to the context. Keep diffusion on the selected
			// GPU (preferring CUDA / highest free VRAM discrete GPU in Auto mode).
			std::string backend;
			if (is_cpu) backend = "cpu";
			else {
				std::string resolved_gpu;
				select_best_ggml_gpu_device(ggml, selected_gpu_device, &resolved_gpu);
				backend = resolved_gpu;
				if (is_text_encode_cpu) backend = backend.empty() ? "te=cpu" : "all=" + backend + ",te=cpu";
			}
			const bool backendReady = backend.empty() || sd_opt_set_string(ctx_opt, "backend", backend.c_str()) == SD_STATUS_OK;
			if (offload_to_cpu)
			{
				sd_opt_set_string(ctx_opt, "params_backend", "*=cpu"); // --offload-to-cpu param in the command line tool, allows larger models in small vram by offloading model to CPU RAM, but can still use the GPU for generation
			}

			sd_ctx_t* sd_ctx = nullptr;
			set_progress(L"Preparing model");
			sd_status_t ctx_status = (!backendReady || download_failed || cancel_request.load()) ? SD_STATUS_CANCELLED : sd_ctx_create(ctx_opt, &sd_ctx);
			sd_opt_free(ctx_opt);
			if (ctx_status == SD_STATUS_OK && sd_ctx != nullptr)
			{
				{
					std::lock_guard lock(cancelMutex);
					activeContext = sd_ctx;
				}
				sd_progress_options_t prog_opts = {};
				prog_opts.console_progress = false;
				// Interval zero alone still requests a final preview.
				prog_opts.preview.mode = preview_interval ? "proj" : "none";
				prog_opts.preview.interval = preview_interval;
				prog_opts.preview.denoised = preview_interval != 0;
				sd_ctx_set_progress_callback(sd_ctx, sd_progress_cb, &prog_ctx, &prog_opts);

				if (mode == MODE::VIDEO)
				{
					const int w2 = max(2, (canvasWidth + 1) & ~1), h2 = max(2, (canvasHeight + 1) & ~1);
					sd_vid_gen_opt_t* vid_opt = sd_vid_gen_opt_create();
					sd_opt_set_int(vid_opt, "width", w2);
					sd_opt_set_int(vid_opt, "height", h2);
					sd_opt_set_string(vid_opt, "prompt", prompt.c_str());
					sd_opt_set_string(vid_opt, "negative_prompt", negative_prompt.c_str());

					sd_opt_set_float(vid_opt, "strength", 1.0);

					sd_opt_set_bool(vid_opt, "vae_tiling.enabled", tiling_enabled);

					if (video_model == VIDEO_MODEL::LTX_2_5)
					{
						// Leave scheduler & flow_shift unset so sd.cpp uses LTX-2.5 distilled defaults (ltx2 scheduler)
						sd_opt_set_string(vid_opt, "sample.method", "euler");
						sd_opt_set_int(vid_opt, "sample.steps", 8);
						sd_opt_set_float(vid_opt, "sample.guidance.txt_cfg", 1.0);
					}
					else if (video_model == VIDEO_MODEL::MINIMAX_H3)
					{
						// HyperFlow H3 Flash 8-step distilled schedule (stronger motion than 6-step; includes video flow shift 12)
						static const float hyperflow_h3_flash_8_sigmas[] = {
							1.0f, 0.993909776f, 0.9842875f, 0.966063678f, 0.923076928f, 0.834942341f, 0.696852028f, 0.468753338f, 0.0f
						};
						sd_opt_set_string(vid_opt, "sample.method", "euler");
						const bool turbo = (adapters & lora::Light) != 0;
						sd_opt_set_int(vid_opt, "sample.steps", turbo ? 4 : adapters ? 20 : 8);
						sd_opt_set_float(vid_opt, "sample.flow_shift", 12.0);
						if (!adapters)
							sd_opt_set_floats(vid_opt, "sample.sigmas", hyperflow_h3_flash_8_sigmas, ARRAYSIZE(hyperflow_h3_flash_8_sigmas));
						else if (turbo)
							sd_opt_set_string(vid_opt, "sample.scheduler", "simple");
						sd_opt_set_float(vid_opt, "sample.guidance.txt_cfg", 1.0f);
					}

					auto render = [&]() -> bool {
						if (!loras.empty() && sd_opt_set_loras(vid_opt, "loras", loras.data(), loras.size()) != SD_STATUS_OK)
							return false;
						auto imageTensor = [&](const unsigned char* pixels, int width, int height) -> sd_tensor_t* {
							if (!pixels || width <= 0 || height <= 0) return nullptr;
							auto rgb = rgba2ref(pixels, width, height);
							if (!rgb.data) return nullptr;
							int64_t shape[] = {3, rgb.width, rgb.height};
							auto tensor = sd_tensor_create(SD_TENSOR_U8, 3, shape, rgb.data, (size_t)rgb.width*rgb.height*3);
							free(rgb.data);
							return tensor;
						};

						// Only the canvas can supply a still keyframe. Ref2VA takes the
						// canvas (if present) and every strip image as independent references.
						sd_tensor_t* still = nullptr;
						if (useCanvasImage) {
							still = rgba2 ? imageTensor(rgba2, disp_w, disp_h) : imageTensor(rgba, w, h);
							if (!still) return false;
						}
						if (is_minimax_video && !reference_images.empty()) {
							std::vector<sd_tensor_t*> refs;
							if (still) refs.push_back(still);
							for (const auto& image : reference_images) {
								auto tensor = imageTensor(image.rgba, image.w, image.h);
								if (!tensor) break;
								refs.push_back(tensor);
							}
							bool ready = refs.size() == reference_images.size() + (still ? 1 : 0) &&
								sd_opt_set_tensors(vid_opt, "ref_images", refs.data(), refs.size()) == SD_STATUS_OK;
							for (auto tensor : refs) sd_tensor_free(tensor);
							if (!ready) {
								final_errors = "Could not prepare the video reference images.";
								return false;
							}
						} else if (still) {
							auto status = sd_opt_set_tensor(vid_opt, "init_image", still);
							sd_tensor_free(still);
							if (status != SD_STATUS_OK) return false;
						}

						std::error_code ec;
						auto dir = std::filesystem::path(originalWorkingDir) / L"output" / L"video";
						std::filesystem::create_directories(dir, ec);
						if (ec) { final_errors = "Cannot create video output directory."; return false; }
						time_t now = std::time(nullptr);
						tm date = {};
						localtime_s(&date, &now);
						std::wstringstream name;
						name << std::put_time(&date, L"%Y-%m-%d %H-%M-%S");
						auto file = dir / (name.str() + L".mp4");
						for (int i = 1; std::filesystem::exists(file, ec); ++i)
							file = dir / (name.str() + L"-" + std::to_wstring(i) + L".mp4");

						const bool swap = (adapters & lora::Character) != 0;
						video_output::Movie movie(w2, h2, fps, is_minimax_video && !source.empty() && !swap);
						video_output::Movie reference(w2, h2, 24, true);
						const bool generateAudio = true;
						if (!source.empty()) set_progress(L"Reading source video");
						if (!source.empty() && !video_output::append_source(swap ? reference : movie, source,
							file.wstring(), generateAudio, swap ? seconds * 24 : 0)) {
							final_errors = "Could not decode or encode the open video and its soundtrack.";
							return false;
						}
						if ((source.empty() || swap) && !movie.open(file.wstring(), generateAudio)) {
							final_errors = "Could not initialize the MP4 encoder.";
							return false;
						}

						// Ref2VA takes a paired video/audio reference, never an init_image.
						auto condition = [&]() -> bool {
							auto& input = swap ? reference : movie;
							if (!input.frames) return true;
							if (!is_minimax_video) {
								int64_t shape[] = {3, w2, h2};
								auto t = sd_tensor_create(SD_TENSOR_U8, 3, shape, movie.last.data(), movie.last.size());
								if (!t) return false;
								auto status = sd_opt_set_tensor(vid_opt, "init_image", t);
								sd_tensor_free(t);
								return status == SD_STATUS_OK;
							}
							std::vector<const void*> chunks;
							for (const auto& frame : input.context) chunks.push_back(frame.data());
							if (chunks.empty()) chunks.push_back(input.last.data());
							if (!swap) chunks.back() = input.last.data();
							// H3's temporal VAE accepts 5 + 17k frames at 24 fps.
							int count = chunks.size() == 22 ? 22 : 5;
							if (swap) {
								while (count < (int)chunks.size()) count += 17;
								chunks.resize(count, chunks.back());
								input.tail.resize((size_t)count * video_output::rate / 24 * 2, 0.f);
							}
							if ((int)chunks.size() < count) chunks.insert(chunks.begin(), count-chunks.size(), chunks.front());
							int64_t shape[] = {3, w2, h2, count};
							auto clip = sd_tensor_create_from_chunks(SD_TENSOR_U8, 4, shape,
								chunks.data()+chunks.size()-count, count, (size_t)w2*h2*3);
							if (!clip) return false;
							sd_video_t ref = {clip, 24};
							sd_tensor_t* audio = nullptr;
							int64_t audioShape[] = {2, count*video_output::rate/24};
							size_t size = (size_t)audioShape[1]*2;
							if (input.tail.size() >= size) {
								auto start = input.tail.data()+input.tail.size()-size;
								if (std::any_of(start, start+size, [](float x){ return x != 0; })) {
									audio = sd_tensor_create(SD_TENSOR_F32, 2, audioShape, start, size*sizeof(float));
									if (!audio) { sd_tensor_free(clip); return false; }
									ref.audio = {video_output::rate, audio};
								}
							}
							auto status = sd_opt_set_videos(vid_opt, "ref_videos", &ref, 1);
							sd_tensor_free(clip);
							if (audio) sd_tensor_free(audio);
							input.captureContext = false;
							input.context.clear();
							input.tail.clear();
							return status == SD_STATUS_OK;
						};

						const bool join = movie.frames != 0;
						// H3 references and output use its native 24 fps clock.
						const int modelFps = is_minimax_video ? 24 : fps;
						// Skip the shared I2V anchor or use one H3 frame as audio pre-roll.
						const int skip = join ? 1 : 0;
						const int needed = seconds*modelFps + skip;
						int requested = max(needed, 5);
						int aligned = sd_ctx_get_video_frame_count(sd_ctx, nullptr, requested);
						while (aligned > 0 && aligned < needed && requested < needed+32)
							aligned = sd_ctx_get_video_frame_count(sd_ctx, nullptr, ++requested);
						if (aligned < needed || !condition()) return false;
						sd_opt_set_int(vid_opt, "video_frames", requested);
						sd_opt_set_int(vid_opt, "fps", modelFps);
						sd_opt_set_int(vid_opt, "seed", seed);
						if (join && is_minimax_video) {
							std::string continuation = "Continue immediately from the end of the reference video, preserving the motion, camera, voices and ambient sound. ";
							sd_opt_set_string(vid_opt, "prompt", (continuation + prompt).c_str());
						}
						if (cancel_request.load()) return false;
						sd_result_t* raw = nullptr;
						set_progress(L"Generating video");
						auto status = sd_generate_video(sd_ctx, vid_opt, &raw);
						std::unique_ptr<sd_result_t, PFN_sd_result_free> result(raw, sd_result_free);
						if (status != SD_STATUS_OK || !raw || cancel_request.load()) return false;
						set_progress(L"Encoding video");
						const int actual = sd_result_get_fps(raw);
						if ((actual > 0 && actual != modelFps) || sd_result_get_image_count(raw) < (size_t)needed) {
							final_errors = "The model returned an unexpected frame rate or too few frames.";
							return false;
						}
						auto audio = sd_result_get_audio(raw);
						auto data = audio ? audio->data : nullptr;
						const float* sound = data ? (const float*)sd_tensor_data(data) : nullptr;
						int channels = data ? (int)sd_tensor_dim(data, 0) : 0;
						int64_t length = data ? sd_tensor_dim(data, 1) : 0;
						if (generateAudio && (!sound || !audio->sample_rate || channels < 1 || length < 1)) {
							final_errors = "The model returned no usable soundtrack.";
							return false;
						}
						// Trim alignment padding. Bridge the cut with a short dissolve for
						// reference-conditioned clips, which have no exact shared keyframe.
						const int64_t sourceSamples = movie.frames*video_output::rate/fps;
						const auto anchor = std::move(movie.last);
						const int blend = join ? min(fps/4, is_minimax_video ? max(1, fps/6) : 2) : 0;
						std::vector<uint8_t> pixels((size_t)w2*h2*3);
						for (int i = 0; i < seconds*fps; ++i) {
							if (cancel_request.load()) return false;
							auto frame = sd_result_get_image(raw, skip + i*modelFps/fps);
							if (!frame || sd_tensor_dim(frame, 0) != 3) return false;
							auto rgb = (const uint8_t*)sd_tensor_data(frame);
							int fw = (int)sd_tensor_dim(frame, 1), fh = (int)sd_tensor_dim(frame, 2);
							if (!rgb || fw <= 0 || fh <= 0) return false;
							if (fw != w2 || fh != h2) {
								if (!stbir_resize_uint8_srgb(rgb, fw, fh, 0, pixels.data(), w2, h2, 0, STBIR_RGB)) return false;
								rgb = pixels.data();
							}
							if (i < blend) {
								for (size_t j = 0; j < pixels.size(); ++j)
									pixels[j] = (uint8_t)((anchor[j]*(blend-i) + rgb[j]*(i+1))/(blend+1));
								rgb = pixels.data();
							}
							const int64_t offset = int64_t(skip)*video_output::rate/modelFps + movie.frames*video_output::rate/fps - sourceSamples;
							auto read = [&](int j, int channel) -> float {
								if (!sound || !channels) return 0;
								double pos = double(offset+j)*audio->sample_rate/video_output::rate;
								int64_t k = (int64_t)pos;
								if (k >= length) return 0;
								int c = channels == 1 ? 0 : channel;
								float a = sound[k*channels+c], b = sound[min(k+1,length-1)*channels+c];
								return a + (b-a)*float(pos-k);
							};
							if (!movie.frame(rgb) || !movie.soundtrack(read, join && i == 0, skip*video_output::rate/modelFps)) {
								final_errors = "Could not write MP4 samples.";
								return false;
							}
						}
						set_progress(L"Saving video");
						if (cancel_request.load() || !movie.finish()) return false;
						EnterCriticalSection(&image_cs);
						w = w2;
						h = h2;
						free(rgba);
						rgba = (unsigned char*)malloc((size_t)w*h*4);
						if (rgba) rgb2rgba(movie.last.data(), rgba, w, h);
						LeaveCriticalSection(&image_cs);
						push_history(rgba, w, h, false, 0, movie.path.c_str());
						completion.video = movie.path;
						return true;
					};
					HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
					bool ready = SUCCEEDED(com) && SUCCEEDED(MFStartup(MF_VERSION));
					if ((!ready || !render()) && !cancel_request.load() && final_errors.empty()) {
						const char* err = sd_get_last_error();
						final_errors = progress_errors;
						if (final_errors.empty()) final_errors = err && *err ? err : "Video generation or MP4 encoding failed.";
						append_error_log(final_errors.c_str());
					}
					if (ready) MFShutdown();
					if (SUCCEEDED(com)) CoUninitialize();
					sd_opt_free(vid_opt);
				}
				else
				{
					sd_img_gen_opt_t* img_opt = sd_img_gen_opt_create();
					sd_status_t img_status = SD_STATUS_OK;
					// Qwen Image 2.1 requires multiples of 32 even for custom window sizes.
					const int img_w = use_omni ? (w2 + 31) / 32 * 32 : w2;
					const int img_h = use_omni ? (h2 + 31) / 32 * 32 : h2;
					sd_opt_set_int(img_opt, "width", img_w);
					sd_opt_set_int(img_opt, "height", img_h);
					sd_opt_set_int(img_opt, "seed", seed);
					sd_opt_set_float(img_opt, "strength", 1.0);
					sd_opt_set_int(img_opt, "batch_count", batch_count);
					// Only enable VAE tiling above ~1 MP (and keep off for Qwen Image 2.1 to avoid seams).
					const bool use_img_tiling = tiling_enabled && !use_omni && ((int64_t)img_w * img_h > 1024LL * 1024LL);
					sd_opt_set_bool(img_opt, "vae_tiling.enabled", use_img_tiling);
					sd_opt_set_string(img_opt, "prompt", prompt.c_str());
					sd_opt_set_string(img_opt, "negative_prompt", negative_prompt.c_str());

					sd_opt_set_string(img_opt, "sample.method", "euler");
					sd_opt_set_float(img_opt, "sample.guidance.txt_cfg", 1.0);

					if (active_image_model == IMAGE_MODEL::FLUX2_KLEIN_9B)
					{
						sd_opt_set_string(img_opt, "sample.scheduler", "flux2");
						sd_opt_set_int(img_opt, "sample.steps", 4);
					}
					else if (use_flux3)
					{
						// Use the distilled checkpoint's native flow schedule.
						sd_opt_set_int(img_opt, "sample.steps", 16);
					}
					else if (use_omni)
					{
						sd_opt_set_string(img_opt, "sample.scheduler", "simple");
						sd_opt_set_int(img_opt, "sample.steps", 8);
					}
					else if (active_image_model == IMAGE_MODEL::Z_IMAGE_TURBO)
					{
						sd_opt_set_int(img_opt, "sample.steps", 9);
					}
					else if (use_moss)
					{
						if (mode == MODE::IMAGE_EDIT)
						{
							sd_opt_set_string(img_opt, "sample.scheduler", "discrete");
							sd_opt_set_float(img_opt, "sample.guidance.txt_cfg", 3.0);
							sd_opt_set_int(img_opt, "sample.steps", 20);
						}
						else
						{
							sd_opt_set_string(img_opt, "sample.scheduler", "simple");
							sd_opt_set_int(img_opt, "sample.steps", 4);
						}
					}

					std::vector<RefImageRGB> sd_reference_images;
					if (mode == MODE::IMAGE_EDIT)
					{
						RefImageRGB ref_img = {};
						if (rgba2 != nullptr)
						{
							ref_img = rgba2ref(rgba2, disp_w, disp_h);
						}
						else if (rgba != nullptr)
						{
							ref_img = rgba2ref(rgba, w, h);
						}
						if (ref_img.data)
						{
							sd_reference_images.push_back(ref_img);
						}

						// Additional reference images
						for (const auto& rimg : reference_images)
						{
							if (rimg.rgba && rimg.w > 0 && rimg.h > 0)
							{
								RefImageRGB conv = rgba2ref(rimg.rgba, rimg.w, rimg.h);
								if (conv.data)
									sd_reference_images.push_back(conv);
							}
						}
					}

					if (!sd_reference_images.empty())
					{
						std::vector<sd_tensor_t*> ref_tensors;
						for (const auto& r : sd_reference_images)
						{
							int64_t rshape[] = { 3, (int64_t)r.width, (int64_t)r.height };
							sd_tensor_t* t = sd_tensor_create(SD_TENSOR_U8, 3, rshape, r.data, (size_t)r.width * r.height * 3);
							if (t) ref_tensors.push_back(t);
						}
						if (!ref_tensors.empty())
						{
							sd_opt_set_tensors(img_opt, "ref_images", ref_tensors.data(), ref_tensors.size());
							for (auto* t : ref_tensors) sd_tensor_free(t);
						}
					}

					sd_result_t* img_result = nullptr;
					set_progress(L"Generating image");
					if (img_status == SD_STATUS_OK && !loras.empty())
						img_status = sd_opt_set_loras(img_opt, "loras", loras.data(), loras.size());
					if (img_status == SD_STATUS_OK)
						img_status = sd_generate_image(sd_ctx, img_opt, &img_result);
					sd_opt_free(img_opt);
					if (img_status == SD_STATUS_OK && img_result != nullptr)
					{
						set_progress(L"Saving images");
						const int num_images = (int)sd_result_get_image_count(img_result);
						for (int batch_index = 0; batch_index < num_images; ++batch_index)
						{
							const sd_tensor_t* image = sd_result_get_image(img_result, (size_t)batch_index);
							if (!image) continue;
							const uint8_t* idata = (const uint8_t*)sd_tensor_data(image);
							const int channels = (int)sd_tensor_dim(image, 0);
							const int iw = (int)sd_tensor_dim(image, 1);
							const int ih = (int)sd_tensor_dim(image, 2);
							if (idata && (channels == 3 || channels == 4) && iw > 0 && ih > 0)
							{
								EnterCriticalSection(&image_cs);
								w = iw;
								h = ih;
								if (rgba)
								{
									free(rgba);
									rgba = nullptr;
								}
								rgba = (unsigned char*)malloc((size_t)w * h * 4);
								if (channels == 4)
									memcpy(rgba, idata, (size_t)w * h * 4);
								else
									rgb2rgba(idata, rgba, w, h);
								LeaveCriticalSection(&image_cs);
								push_history(rgba, w, h, true, batch_index); // save output!
							}
						}
						sd_result_free(img_result);
					}
					else
					{
						final_errors = progress_errors;
						if (final_errors.empty())
						{
							const char* err = sd_get_last_error();
							if (err && err[0])
							{
								final_errors = err;
								append_error_log(err);
							}
						}
					}
					for (auto& x : sd_reference_images)
					{
						free(x.data);
					}
				}
				sd_ctx_set_progress_callback(sd_ctx, nullptr, nullptr, nullptr);
				{
					std::lock_guard lock(cancelMutex);
					activeContext = nullptr;
				}
				sd_ctx_free(sd_ctx);
			}
			else
			{
				final_errors = progress_errors;
				if (final_errors.empty())
				{
					const char* err = sd_get_last_error();
					if (err && err[0]) final_errors = err;
				}
			}
			sd_set_log_callback(nullptr, nullptr, false);

			while (true)
			{
				size_t n = ggml_backend_reg_count();
				if (0 == n) break;
				ggml_backend_reg_t reg = ggml_backend_reg_get(n - 1);
				if (reg)
				{
					ggml_backend_unload(reg);
				}
			}

			FreeLibrary(stable_diffusion);
			FreeLibrary(ggml);
		}
	});

	SetThreadDescription((HANDLE)worker.native_handle(), L"AI");

	worker.detach();

	// Start lightweight animation timer (indeterminate activity indicator)
	SetTimer(window, IDT_ANIM, 40, NULL); // ~25 fps
}

void save_settings(HWND hWnd = nullptr)
{
	HKEY hKey = nullptr;
	if (RegCreateKeyExW(HKEY_CURRENT_USER, L"Software\\mini-ai", 0, nullptr, REG_OPTION_NON_VOLATILE, KEY_WRITE, nullptr, &hKey, nullptr) == ERROR_SUCCESS)
	{
		auto write_dword = [&](const wchar_t* name, DWORD val) {
			RegSetValueExW(hKey, name, 0, REG_DWORD, (const BYTE*)&val, sizeof(val));
		};
		write_dword(L"GenWidth", (DWORD)w2);
		write_dword(L"GenHeight", (DWORD)h2);
		write_dword(L"TextHeight", (DWORD)text_height);
		write_dword(L"OffloadToCPU", offload_to_cpu ? 1 : 0);
		write_dword(L"TextEncodeCPU", is_text_encode_cpu ? 1 : 0);
		write_dword(L"UseCPU", is_cpu ? 1 : 0);
		write_dword(L"VaeTiling", tiling_enabled ? 1 : 0);
		write_dword(L"LoraGenerate", lora::generate);
		write_dword(L"LoraEdit", lora::edit);
		write_dword(L"LoraVideo", lora::video);
		write_dword(L"Mode", (DWORD)mode);
		write_dword(L"ImageModel", (DWORD)image_model);
		write_dword(L"EditModel", (DWORD)edit_model);
		write_dword(L"TextModel", (DWORD)text_model);
		write_dword(L"VideoModel", (DWORD)video_model);
		write_dword(L"BatchCount", (DWORD)batch_count);
		write_dword(L"PreviewInterval", preview_interval);
		write_dword(L"VideoFPS", (DWORD)video_fps);
		write_dword(L"VideoSeconds", (DWORD)video_seconds);
		wchar_t gpuBuf[128] = {};
		MultiByteToWideChar(CP_UTF8, 0, selected_gpu_device.c_str(), -1, gpuBuf, ARRAYSIZE(gpuBuf));
		RegSetValueExW(hKey, L"GpuDevice", 0, REG_SZ, (const BYTE*)gpuBuf, (DWORD)((wcslen(gpuBuf) + 1) * sizeof(wchar_t)));
		if (hWnd)
		{
			WINDOWPLACEMENT wp = {};
			wp.length = sizeof(wp);
			if (GetWindowPlacement(hWnd, &wp))
				RegSetValueExW(hKey, L"WindowPlacement", 0, REG_BINARY, (const BYTE*)&wp, sizeof(wp));
		}
		RegCloseKey(hKey);
	}
}

// Small modal window to enter the generation resolution in pixels.
// in_out_w / in_out_h: initial values on input, entered values on output. Returns true if user pressed OK with valid values.
bool show_resolution_dialog(HWND parent, int& in_out_w, int& in_out_h)
{
	enum { IDC_RES_WIDTH = 301, IDC_RES_HEIGHT = 302 };
	static const int res_min = 64, res_max = 8192;
	struct State
	{
		HWND hWidth = nullptr;
		HWND hHeight = nullptr;
		bool done = false;
		bool ok = false;
		int w = 0, h = 0;
	};
	static State* st = nullptr;
	static bool registered = false;
	static HBRUSH hDlgBg = CreateSolidBrush(RGB(30, 30, 30));

	if (st != nullptr)
		return false; // already open

	if (!registered)
	{
		WNDCLASSEXW wc = {};
		wc.cbSize = sizeof(wc);
		wc.lpfnWndProc = [](HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) -> LRESULT {
			auto close = [hWnd]() {
				// Re-enable the owner before destroying so activation returns to it
				EnableWindow(GetWindow(hWnd, GW_OWNER), TRUE);
				DestroyWindow(hWnd);
			};
			switch (msg)
			{
			case WM_COMMAND:
				if (LOWORD(wParam) == IDOK && st)
				{
					wchar_t text[32] = {};
					GetWindowText(st->hWidth, text, ARRAYSIZE(text));
					const int nw = _wtoi(text);
					GetWindowText(st->hHeight, text, ARRAYSIZE(text));
					const int nh = _wtoi(text);
					if (nw < res_min || nw > res_max || nh < res_min || nh > res_max)
					{
						wchar_t msgtext[128] = {};
						_snwprintf(msgtext, ARRAYSIZE(msgtext), L"Width and height must be between %d and %d pixels.", res_min, res_max);
						MessageBox(hWnd, msgtext, L"Resolution", MB_OK | MB_ICONWARNING);
						HWND bad = (nw < res_min || nw > res_max) ? st->hWidth : st->hHeight;
						SetFocus(bad);
						SendMessage(bad, EM_SETSEL, 0, -1);
						return 0;
					}
					st->w = nw;
					st->h = nh;
					st->ok = true;
					close();
					return 0;
				}
				if (LOWORD(wParam) == IDCANCEL)
				{
					close();
					return 0;
				}
				break;
			case WM_CLOSE:
				close();
				return 0;
			case WM_DESTROY:
				if (st) st->done = true;
				return 0;
			case WM_CTLCOLORSTATIC:
			case WM_CTLCOLOREDIT:
			case WM_CTLCOLORBTN:
				SetTextColor((HDC)wParam, RGB(220, 220, 220));
				SetBkColor((HDC)wParam, RGB(30, 30, 30));
				return (LRESULT)hDlgBg;
			}
			return DefWindowProc(hWnd, msg, wParam, lParam);
		};
		wc.hInstance = GetModuleHandle(NULL);
		wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
		wc.hbrBackground = hDlgBg;
		wc.lpszClassName = L"mini-ai-resolution";
		RegisterClassExW(&wc);
		registered = true;
	}

	State state;
	st = &state;

	const int client_w = 320, client_h = 172;
	const DWORD style = WS_POPUP | WS_CAPTION | WS_SYSMENU;
	const DWORD ex_style = WS_EX_DLGMODALFRAME;
	RECT wr = { 0, 0, client_w, client_h };
	AdjustWindowRectEx(&wr, style, FALSE, ex_style);
	const int win_w = wr.right - wr.left;
	const int win_h = wr.bottom - wr.top;
	RECT prc = {};
	GetWindowRect(parent, &prc);
	const int x = prc.left + ((prc.right - prc.left) - win_w) / 2;
	const int y = prc.top + ((prc.bottom - prc.top) - win_h) / 2;

	HINSTANCE hInst = GetModuleHandle(NULL);
	HWND dlg = CreateWindowEx(ex_style, L"mini-ai-resolution", L"Resolution", style, x, y, win_w, win_h, parent, NULL, hInst, NULL);
	if (!dlg)
	{
		st = nullptr;
		return false;
	}

	const int margin = 16, label_w = 120, row_h = 34, btn_w = 100, btn_h = 40;
	const int edit_x = margin + label_w;
	const int edit_w = client_w - edit_x - margin;
	HWND hLblW = CreateWindow(L"STATIC", L"Width (px):", WS_CHILD | WS_VISIBLE | SS_LEFT | SS_CENTERIMAGE, margin, margin, label_w, row_h, dlg, NULL, hInst, NULL);
	state.hWidth = CreateWindowEx(0, L"EDIT", NULL, WS_CHILD | WS_VISIBLE | WS_BORDER | WS_TABSTOP | ES_NUMBER | ES_AUTOHSCROLL, edit_x, margin, edit_w, row_h, dlg, (HMENU)IDC_RES_WIDTH, hInst, NULL);
	HWND hLblH = CreateWindow(L"STATIC", L"Height (px):", WS_CHILD | WS_VISIBLE | SS_LEFT | SS_CENTERIMAGE, margin, margin + row_h + 10, label_w, row_h, dlg, NULL, hInst, NULL);
	state.hHeight = CreateWindowEx(0, L"EDIT", NULL, WS_CHILD | WS_VISIBLE | WS_BORDER | WS_TABSTOP | ES_NUMBER | ES_AUTOHSCROLL, edit_x, margin + row_h + 10, edit_w, row_h, dlg, (HMENU)IDC_RES_HEIGHT, hInst, NULL);
	const int btn_y = client_h - margin - btn_h;
	HWND hOk = CreateWindow(L"BUTTON", L"OK", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON, client_w - margin - btn_w * 2 - 8, btn_y, btn_w, btn_h, dlg, (HMENU)IDOK, hInst, NULL);
	HWND hCancel = CreateWindow(L"BUTTON", L"Cancel", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON, client_w - margin - btn_w, btn_y, btn_w, btn_h, dlg, (HMENU)IDCANCEL, hInst, NULL);

	HFONT hFont = CreateFont(24, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
	for (HWND ctl : { hLblW, state.hWidth, hLblH, state.hHeight, hOk, hCancel })
	{
		SendMessage(ctl, WM_SETFONT, (WPARAM)hFont, TRUE);
	}
	SendMessage(state.hWidth, EM_LIMITTEXT, 4, 0);
	SendMessage(state.hHeight, EM_LIMITTEXT, 4, 0);

	wchar_t text[32] = {};
	_snwprintf(text, ARRAYSIZE(text), L"%d", in_out_w);
	SetWindowText(state.hWidth, text);
	_snwprintf(text, ARRAYSIZE(text), L"%d", in_out_h);
	SetWindowText(state.hHeight, text);

	BOOL darkmode = TRUE;
	DwmSetWindowAttribute(dlg, DWMWA_USE_IMMERSIVE_DARK_MODE, &darkmode, sizeof(darkmode));
	SetWindowTheme(state.hWidth, L"DarkMode_Explorer", NULL);
	SetWindowTheme(state.hHeight, L"DarkMode_Explorer", NULL);
	SetWindowTheme(hOk, L"DarkMode_Explorer", NULL);
	SetWindowTheme(hCancel, L"DarkMode_Explorer", NULL);

	// Modal: disable owner and run a local message loop until the dialog is closed
	EnableWindow(parent, FALSE);
	ShowWindow(dlg, SW_SHOW);
	SetFocus(state.hWidth);
	SendMessage(state.hWidth, EM_SETSEL, 0, -1);

	MSG m = {};
	while (!state.done)
	{
		const BOOL r = GetMessage(&m, NULL, 0, 0);
		if (r == 0)
		{
			PostQuitMessage((int)m.wParam); // forward quit to the main loop
			break;
		}
		if (r == -1)
			break;
		if (!IsDialogMessage(dlg, &m)) // handles Tab, Enter (OK) and Esc (Cancel)
		{
			TranslateMessage(&m);
			DispatchMessage(&m);
		}
	}

	if (IsWindow(dlg))
	{
		EnableWindow(parent, TRUE);
		DestroyWindow(dlg);
	}
	EnableWindow(parent, TRUE);
	SetForegroundWindow(parent);
	DeleteObject(hFont);

	st = nullptr;
	if (state.ok)
	{
		in_out_w = state.w;
		in_out_h = state.h;
	}
	return state.ok;
}

struct GenerationAnimState
{
	bool active = false;
	ULONGLONG start_ms = 0;
	ULONGLONG last_ms = 0;
	float time_s = 0.0f;
	float smooth_percent = 0.0f;
	int last_percent = -1;
	float step_pulse = 1.0f;   // 0..1 expanding ripple when progress advances
	float cancel_blend = 0.0f; // 0 = aurora palette, 1 = stopping amber/crimson
};
static GenerationAnimState g_gen_anim;

// Lightweight CPU-only generation visualizer blended directly into the 32-bit BGRA DIB.
// Zero heap allocations, zero GPU/VRAM usage, sparse region rendering (<0.4ms/frame).
static void draw_generation_visualizer(unsigned char* bits, int width, int height, int percent, bool stopping)
{
	constexpr float TAU = 6.28318530718f;
	const ULONGLONG now = GetTickCount64();

	if (!g_gen_anim.active)
	{
		g_gen_anim.active = true;
		g_gen_anim.start_ms = now;
		g_gen_anim.last_ms = now;
		g_gen_anim.time_s = 0.0f;
		g_gen_anim.smooth_percent = percent >= 0 ? (float)percent : 0.0f;
		g_gen_anim.last_percent = percent;
		g_gen_anim.step_pulse = 1.0f;
		g_gen_anim.cancel_blend = stopping ? 1.0f : 0.0f;
	}

	float dt = (float)(now - g_gen_anim.last_ms) * 0.001f;
	if (dt < 0.0f) dt = 0.0f;
	if (dt > 0.1f) dt = 0.1f;
	g_gen_anim.last_ms = now;
	g_gen_anim.time_s += dt;
	const float t = g_gen_anim.time_s;

	// Smooth fade-in on start
	const float fade_in = fminf(1.0f, t * 2.8f);
	const float ease_in = fade_in * fade_in * (3.0f - 2.0f * fade_in);

	// Smoothly track progress & trigger subtle pulse on step advance
	if (percent >= 0)
	{
		if (g_gen_anim.last_percent < 0 || percent < g_gen_anim.last_percent)
		{
			g_gen_anim.smooth_percent = (float)percent;
		}
		else if (percent > g_gen_anim.last_percent)
		{
			g_gen_anim.step_pulse = 0.0f;
		}
		const float alpha_smooth = 1.0f - expf(-dt * 8.0f);
		g_gen_anim.smooth_percent += ((float)percent - g_gen_anim.smooth_percent) * alpha_smooth;
	}
	g_gen_anim.last_percent = percent;

	if (g_gen_anim.step_pulse < 1.0f)
	{
		g_gen_anim.step_pulse = fminf(1.0f, g_gen_anim.step_pulse + dt * 1.45f);
	}

	const float cancel_target = stopping ? 1.0f : 0.0f;
	g_gen_anim.cancel_blend += (cancel_target - g_gen_anim.cancel_blend) * (1.0f - expf(-dt * 6.0f));
	const float cb = g_gen_anim.cancel_blend;
	const float pulse_boost = (g_gen_anim.step_pulse < 1.0f)
		? (1.0f - g_gen_anim.step_pulse) * (1.0f - g_gen_anim.step_pulse)
		: 0.0f;

	// Precompute 256-entry iridescent aurora palette LUT on the stack (zero trig in pixel loops)
	// Electric cyan -> luminous violet -> orchid rose -> aquamarine (or warm amber/crimson when stopping)
	float pal_r[256], pal_g[256], pal_b[256];
	for (int i = 0; i < 256; ++i)
	{
		const float a = TAU * ((float)i * (1.0f / 256.0f));
		float r = 0.50f + 0.44f * cosf(a + TAU * 0.55f);
		float g = 0.58f + 0.36f * cosf(a + TAU * 0.25f);
		float b = 0.78f + 0.22f * cosf(a + TAU * 0.05f);
		if (cb > 0.001f)
		{
			const float sr = 1.00f;
			const float sg = 0.36f + 0.16f * cosf(a);
			const float sb = 0.20f + 0.08f * sinf(a);
			r += (sr - r) * cb;
			g += (sg - g) * cb;
			b += (sb - b) * cb;
		}
		pal_r[i] = r;
		pal_g[i] = g;
		pal_b[i] = b;
	}
	auto sample_pal = [&](float u, float& cr, float& cg, float& cb_out)
	{
		const int idx = ((int)floorf(u * 256.0f)) & 255;
		cr = pal_r[idx];
		cg = pal_g[idx];
		cb_out = pal_b[idx];
	};

	// Fast screen-luminous pixel blend (no division, preserves image highlights naturally)
	auto blend_screen = [bits, width](int x, int y, int sr, int sg, int sb)
	{
		unsigned char* p = bits + ((size_t)y * width + x) * 4;
		int b = p[0] + ((sb * (255 - p[0])) >> 8) + (sb >> 3);
		int g = p[1] + ((sg * (255 - p[1])) >> 8) + (sg >> 3);
		int r = p[2] + ((sr * (255 - p[2])) >> 8) + (sr >> 3);
		p[0] = (unsigned char)(b > 255 ? 255 : b);
		p[1] = (unsigned char)(g > 255 ? 255 : g);
		p[2] = (unsigned char)(r > 255 ? 255 : r);
	};

	// ------------------------------------------------------------------------
	// 1. Prismatic Flowing Edge Aurora (seamless wrap + C1-smooth corners)
	// ------------------------------------------------------------------------
	const int min_dim = min(width, height);
	const int thickness = std::clamp(min_dim / 14, 14, 34);
	float fall_lut[36];
	fall_lut[0] = 0.96f; // crisp specular hairline along the glass edge
	fall_lut[1] = 0.72f;
	for (int d = 2; d < thickness; ++d)
	{
		float f = 1.0f - (float)d / (float)thickness;
		fall_lut[d] = 0.56f * f * f * sqrtf(f);
	}

	const float inv_peri = 1.0f / (float)(2 * (width + height));
	const float w1_phase = -t * 0.19f;
	const float w2_phase = t * 0.13f + 0.31f;
	const float w3_phase = -t * 0.34f + 0.67f;
	const float hue_drift = -t * 0.085f;
	const float aurora_gain = ease_in * (1.0f + 0.22f * pulse_boost);

	auto eval_edge = [&](float pcoord, float& r_out, float& g_out, float& b_out)
	{
		const float u = pcoord * inv_peri;
		const float w1 = 0.5f + 0.5f * cosf(TAU * (u + w1_phase));
		const float w2 = 0.5f + 0.5f * cosf(TAU * (2.0f * u + w2_phase));
		const float w3 = 0.5f + 0.5f * cosf(TAU * (3.0f * u + w3_phase));
		const float energy = (0.24f + 0.48f * (w1 * w1) + 0.28f * (w2 * w2) + 0.12f * w3) * aurora_gain;
		float cr, cg, cb_c;
		// Integer frequency (1.0f * u) guarantees 100% seamless hue wrap at (0, 0)
		sample_pal(u + hue_drift + 0.09f * w2, cr, cg, cb_c);
		const float s = energy * 245.0f;
		r_out = cr * s;
		g_out = cg * s;
		b_out = cb_c * s;
	};

	const int T = min(thickness, min_dim / 2);
	// Interior straight spans (excluding the 4 T x T corner squares)
	for (int x = T; x < width - T; ++x)
	{
		float er, eg, eb;
		eval_edge((float)x, er, eg, eb);
		for (int d = 0; d < T; ++d)
		{
			const float f = fall_lut[d];
			blend_screen(x, d, (int)(er * f), (int)(eg * f), (int)(eb * f));
		}
		eval_edge((float)(width + height + (width - 1 - x)), er, eg, eb);
		for (int d = 0; d < T; ++d)
		{
			const float f = fall_lut[d];
			blend_screen(x, height - 1 - d, (int)(er * f), (int)(eg * f), (int)(eb * f));
		}
	}
	for (int y = T; y < height - T; ++y)
	{
		float er, eg, eb;
		eval_edge((float)(width + y), er, eg, eb);
		for (int d = 0; d < T; ++d)
		{
			const float f = fall_lut[d];
			blend_screen(width - 1 - d, y, (int)(er * f), (int)(eg * f), (int)(eb * f));
		}
		eval_edge((float)(2 * width + height + (height - 1 - y)), er, eg, eb);
		for (int d = 0; d < T; ++d)
		{
			const float f = fall_lut[d];
			blend_screen(d, y, (int)(er * f), (int)(eg * f), (int)(eb * f));
		}
	}
	// 4 smooth optical corners (probabilistic union 1 - (1-fx)*(1-fy): zero diagonal Mach band)
	auto draw_corner = [&](int ox, int oy, int sx, int sy, float p_horiz_base, float p_horiz_dir, float p_vert_base, float p_vert_dir)
	{
		float hr[36], hg[36], hb[36], vr[36], vg[36], vb[36];
		for (int i = 0; i < T; ++i)
		{
			eval_edge(p_horiz_base + p_horiz_dir * (float)i, hr[i], hg[i], hb[i]);
			eval_edge(p_vert_base + p_vert_dir * (float)i, vr[i], vg[i], vb[i]);
		}
		for (int dy = 0; dy < T; ++dy)
		{
			const float fy = fall_lut[dy];
			const int py = oy + sy * dy;
			for (int dx = 0; dx < T; ++dx)
			{
				const float fx = fall_lut[dx];
				const float f = fx + fy - fx * fy;
				const float wsum = fx + fy + 1e-5f;
				const float wy = fy / wsum;
				const float wx = fx / wsum;
				const float er = hr[dx] * wy + vr[dy] * wx;
				const float eg = hg[dx] * wy + vg[dy] * wx;
				const float eb = hb[dx] * wy + vb[dy] * wx;
				blend_screen(ox + sx * dx, py, (int)(er * f), (int)(eg * f), (int)(eb * f));
			}
		}
	};
	draw_corner(0, 0, 1, 1, 0.0f, 1.0f, (float)(2 * width + 2 * height), -1.0f);                           // top-left
	draw_corner(width - 1, 0, -1, 1, (float)(width - 1), -1.0f, (float)width, 1.0f);                       // top-right
	draw_corner(width - 1, height - 1, -1, -1, (float)(width + height), 1.0f, (float)(width + height), -1.0f); // bottom-right
	draw_corner(0, height - 1, 1, -1, (float)(2 * width + height - 1), -1.0f, (float)(2 * width + height), 1.0f); // bottom-left

	// ------------------------------------------------------------------------
	// 2. Drifting Latent-Space Motes (R2 quasirandom scatter, zero banding)
	// ------------------------------------------------------------------------
	const float cx = width * 0.5f;
	const float cy = height * 0.5f;
	const float halo_r = std::clamp(min_dim * 0.24f, 44.0f, 114.0f);
	const bool draw_halo = (width >= 140 && height >= 140);

	constexpr int NUM_MOTES = 28;
	for (int i = 0; i < NUM_MOTES; ++i)
	{
		// R2 plastic-constant quasirandom sequence: uniform 2D coverage, zero diagonal lines
		const float fi = (float)(i + 1);
		const float h1 = fmodf(fi * 0.7548776662f + 0.13f, 1.0f);
		const float h2 = fmodf(fi * 0.5698402909f + 0.29f, 1.0f);
		const float h3 = fmodf(fi * 0.3247179572f + 0.07f, 1.0f);

		const float speed_y = 0.028f + 0.044f * h3;
		const float ny = 1.0f - fmodf(h2 + t * speed_y, 1.0f);
		const float nx = fmodf(h1 + 0.032f * sinf(t * (0.50f + 0.60f * h3) + h2 * TAU) + 1.0f, 1.0f);

		const float mx = nx * (float)width;
		const float my = ny * (float)height;

		float edge_alpha = fminf(ny * 7.0f, (1.0f - ny) * 7.0f);
		edge_alpha = fminf(1.0f, edge_alpha);
		if (draw_halo)
		{
			const float mdx = mx - cx, mdy = my - cy;
			const float md2 = mdx * mdx + mdy * mdy;
			const float clear_r2 = (halo_r * 0.90f) * (halo_r * 0.90f);
			if (md2 < clear_r2)
				edge_alpha *= 0.18f + 0.82f * (md2 / clear_r2);
		}

		const float twinkle = 0.32f + 0.68f * (0.5f + 0.5f * sinf(t * (1.7f + 2.3f * h3) + h1 * TAU));
		const float m_alpha = ease_in * edge_alpha * twinkle * 0.76f;
		if (m_alpha < 0.04f) continue;

		float cr, cg, cb_c;
		sample_pal(h1 * 0.9f + hue_drift * 1.2f, cr, cg, cb_c);
		cr = cr * 0.74f + 0.26f;
		cg = cg * 0.74f + 0.26f;
		cb_c = cb_c * 0.74f + 0.26f;

		const float rad = 2.2f + 2.6f * h3;
		const float inv_r2 = 1.0f / (rad * rad);
		const int x0 = max(0, (int)floorf(mx - rad));
		const int x1 = min(width - 1, (int)ceilf(mx + rad));
		const int y0 = max(0, (int)floorf(my - rad));
		const int y1 = min(height - 1, (int)ceilf(my + rad));

		for (int yy = y0; yy <= y1; ++yy)
		{
			const float dy = (float)yy + 0.5f - my;
			const float dy2 = dy * dy;
			for (int xx = x0; xx <= x1; ++xx)
			{
				const float dx = (float)xx + 0.5f - mx;
				const float u = 1.0f - (dx * dx + dy2) * inv_r2;
				if (u <= 0.0f) continue;
				const float g = u * u * u * m_alpha * 220.0f;
				blend_screen(xx, yy, (int)(cr * g), (int)(cg * g), (int)(cb_c * g));
			}
		}
	}

	// ------------------------------------------------------------------------
	// 3. Center Luminous Orbital Progress Halo + Subtle Contrast Scrim
	// ------------------------------------------------------------------------
	if (!draw_halo) return;

	const bool determinate = (percent >= 0 && !stopping);
	const float fill = determinate ? std::clamp(g_gen_anim.smooth_percent * 0.01f, 0.015f, 1.0f) : 0.0f;
	const float tip_ang = fill * TAU;
	const float tip_x = cx + sinf(tip_ang) * halo_r;
	const float tip_y = cy - cosf(tip_ang) * halo_r;

	const float ripple_r = halo_r + g_gen_anim.step_pulse * 30.0f;
	const float ripple_a = (g_gen_anim.step_pulse < 1.0f) ? pulse_boost * 0.48f * ease_in : 0.0f;

	const float glow_pad = 15.0f;
	const float outer_r = (ripple_a > 0.01f) ? fmaxf(halo_r + glow_pad, ripple_r + 7.0f) : (halo_r + glow_pad);
	const float outer_r2 = outer_r * outer_r;
	const float inner_band = halo_r - glow_pad;
	const float inner_band2 = inner_band > 0.0f ? inner_band * inner_band : 0.0f;
	const float inv_halo_r2 = 1.0f / (halo_r * halo_r);

	// Indeterminate dual counter-rotating comet arcs + their leading sparks
	const float ind_head1 = fmodf(t * 0.36f, 1.0f);
	const float ind_len1 = 0.28f + 0.07f * sinf(t * 1.5f);
	const float ind_head2 = fmodf(1.0f - fmodf(t * 0.23f + 0.5f, 1.0f), 1.0f);
	const float ind_len2 = 0.20f + 0.05f * cosf(t * 1.2f);
	const float ind1_x = cx + sinf(ind_head1 * TAU) * halo_r;
	const float ind1_y = cy - cosf(ind_head1 * TAU) * halo_r;
	const float ind2_x = cx + sinf(ind_head2 * TAU) * halo_r;
	const float ind2_y = cy - cosf(ind_head2 * TAU) * halo_r;
	const float tip_pulse = 0.86f + 0.14f * sinf(t * 5.0f);

	float ripple_cr, ripple_cg, ripple_cb;
	sample_pal(0.15f + hue_drift, ripple_cr, ripple_cg, ripple_cb);

	const int bx0 = max(0, (int)floorf(cx - outer_r));
	const int bx1 = min(width - 1, (int)ceilf(cx + outer_r));
	const int by0 = max(0, (int)floorf(cy - outer_r));
	const int by1 = min(height - 1, (int)ceilf(cy + outer_r));

	for (int yy = by0; yy <= by1; ++yy)
	{
		const float dy = (float)yy + 0.5f - cy;
		const float dy2 = dy * dy;
		unsigned char* row = bits + ((size_t)yy * width) * 4;

		for (int xx = bx0; xx <= bx1; ++xx)
		{
			const float dx = (float)xx + 0.5f - cx;
			const float d2 = dx * dx + dy2;
			if (d2 > outer_r2) continue;

			// Soft dark radial scrim inside the halo so white progress text stays crisp
			if (d2 < halo_r * halo_r)
			{
				const float u = 1.0f - d2 * inv_halo_r2;
				const int dark = (int)(u * u * 78.0f * ease_in);
				if (dark > 0)
				{
					const int inv = 255 - dark;
					unsigned char* p = row + xx * 4;
					p[0] = (unsigned char)((p[0] * inv) >> 8);
					p[1] = (unsigned char)((p[1] * inv) >> 8);
					p[2] = (unsigned char)((p[2] * inv) >> 8);
				}
			}

			// Skip angle/sqrt math if strictly inside the central scrim
			if (d2 < inner_band2) continue;

			const float dist = sqrtf(d2);
			const float dr = fabsf(dist - halo_r);

			float add_r = 0.0f, add_g = 0.0f, add_b = 0.0f;

			// Ring track + active luminous arc
			if (dr < glow_pad)
			{
				if (dr < 2.2f)
				{
					const float track = (1.0f - dr / 2.2f) * 0.17f * ease_in;
					add_r += 190.0f * track;
					add_g += 215.0f * track;
					add_b += 255.0f * track;
				}

				float ang = atan2f(dx, -dy) * (1.0f / TAU);
				if (ang < 0.0f) ang += 1.0f;

				float arc_strength = 0.0f;
				float hue_u = ang * 0.9f + hue_drift * 1.4f;

				if (determinate)
				{
					if (ang <= fill)
					{
						// Gentle fade-in at 12 o'clock start + smooth ramp toward leading tip
						const float start_fade = fill < 0.985f ? fminf(1.0f, ang * 55.0f) : 1.0f;
						const float along = ang / fill;
						arc_strength = (0.55f + 0.45f * along) * start_fade;
					}
					else if (fill > 0.985f)
					{
						arc_strength = 1.0f;
					}
				}
				else
				{
					// Arc 1 (clockwise comet with soft leading taper)
					float d1 = ind_head1 - ang;
					if (d1 < 0.0f) d1 += 1.0f;
					if (d1 < ind_len1)
					{
						const float k = 1.0f - d1 / ind_len1;
						const float head_soft = fminf(1.0f, d1 * 90.0f);
						arc_strength = fmaxf(arc_strength, k * k * head_soft);
					}
					// Arc 2 (counter-clockwise secondary harmonic)
					float d2a = ang - ind_head2;
					if (d2a < 0.0f) d2a += 1.0f;
					if (d2a < ind_len2)
					{
						const float k = 1.0f - d2a / ind_len2;
						const float head_soft = fminf(1.0f, d2a * 90.0f);
						const float s2 = k * k * head_soft * 0.74f;
						if (s2 > arc_strength)
						{
							arc_strength = s2;
							hue_u += 0.35f;
						}
					}
				}

				if (arc_strength > 0.005f)
				{
					const float core = dr < 2.4f ? (1.0f - dr / 2.4f) : 0.0f;
					const float bloom_u = 1.0f - dr / glow_pad;
					const float bloom = bloom_u * bloom_u * bloom_u * 0.42f;
					const float intensity = (core * 0.92f + bloom) * arc_strength * ease_in * (1.0f + 0.2f * pulse_boost);

					float cr, cg, cb_c;
					sample_pal(hue_u, cr, cg, cb_c);
					const float lift = core * 0.38f;
					add_r += (cr + (1.0f - cr) * lift) * intensity * 250.0f;
					add_g += (cg + (1.0f - cg) * lift) * intensity * 250.0f;
					add_b += (cb_c + (1.0f - cb_c) * lift) * intensity * 250.0f;
				}

				// Soft glowing leading spark(s)
				auto add_spark = [&](float sx, float sy, float spark_r, float gain)
				{
					const float tdx = (float)xx + 0.5f - sx;
					const float tdy = (float)yy + 0.5f - sy;
					const float td2 = tdx * tdx + tdy * tdy;
					const float r2 = spark_r * spark_r;
					if (td2 < r2)
					{
						const float su = 1.0f - td2 / r2;
						const float sg = su * su * su * ease_in * gain;
						add_r += sg * 0.92f;
						add_g += sg * 0.96f;
						add_b += sg;
					}
				};
				if (determinate && fill < 0.999f)
				{
					add_spark(tip_x, tip_y, 9.0f, tip_pulse * 225.0f);
				}
				else if (!determinate)
				{
					add_spark(ind1_x, ind1_y, 7.0f, 185.0f);
					add_spark(ind2_x, ind2_y, 5.5f, 130.0f);
				}
			}

			// Expanding step-completion ripple
			if (ripple_a > 0.01f)
			{
				const float rdr = fabsf(dist - ripple_r);
				if (rdr < 5.0f)
				{
					const float ru = 1.0f - rdr / 5.0f;
					const float rg = ru * ru * ripple_a * 210.0f;
					add_r += ripple_cr * rg;
					add_g += ripple_cg * rg;
					add_b += ripple_cb * rg;
				}
			}

			if (add_r > 1.0f || add_g > 1.0f || add_b > 1.0f)
			{
				blend_screen(xx, yy,
					(int)(add_r > 255.0f ? 255.0f : add_r),
					(int)(add_g > 255.0f ? 255.0f : add_g),
					(int)(add_b > 255.0f ? 255.0f : add_b));
			}
		}
	}
}

static void configure_cuda_dll_path()
{
	if (!originalWorkingDir[0]) return;
	wchar_t cuda_dir[MAX_PATH] = {};
	_snwprintf(cuda_dir, MAX_PATH, L"%s\\lib\\cuda", originalWorkingDir);
	DWORD attrs = GetFileAttributesW(cuda_dir);
	if (attrs == INVALID_FILE_ATTRIBUTES || !(attrs & FILE_ATTRIBUTE_DIRECTORY))
		return;
	DWORD len = GetEnvironmentVariableW(L"PATH", nullptr, 0);
	std::wstring new_path = cuda_dir;
	if (len > 0)
	{
		std::wstring old_path(len, L'\0');
		DWORD got = GetEnvironmentVariableW(L"PATH", old_path.data(), len);
		old_path.resize(got);
		if (!old_path.empty())
		{
			new_path += L";";
			new_path += old_path;
		}
	}
	SetEnvironmentVariableW(L"PATH", new_path.c_str());
}

// Share pixel sampling between the display DIB and the transparent RGBA cut.
static void render_canvas(unsigned char* dst, bool raw_image)
{
	const int cell = 32;
	const bool draw_video = has_video && video_frame_rgba && video_frame_w > 0 && video_frame_h > 0;
	if (reset_canvas_on_paint.exchange(false)) canvas = {};

	// Fit source into (w2,h2) preserving aspect — same logic as still images
	int fit_w = 0, fit_h = 0;
	int src_w = 0, src_h = 0;
	const unsigned char* src_pixels = nullptr;
	if (draw_video)
	{
		src_w = video_frame_w;
		src_h = video_frame_h;
		src_pixels = video_frame_rgba;
		const float src_aspect = (float)src_w / (float)src_h;
		if ((float)w2 / src_aspect <= (float)h2)
		{
			fit_w = w2;
			fit_h = (int)((float)w2 / src_aspect + 0.5f);
		}
		else
		{
			fit_h = h2;
			fit_w = (int)((float)h2 * src_aspect + 0.5f);
		}
		if (fit_w < 1) fit_w = 1;
		if (fit_h < 1) fit_h = 1;
	}
	else
	{
		const bool native = canvas.zoom > 1 && rgba && w > 0 && h > 0;
		src_w = native ? w : disp_w;
		src_h = native ? h : disp_h;
		src_pixels = native ? rgba : rgba2;
		fit_w = disp_w;
		fit_h = disp_h;
	}
	// Map visible pixels back to the source. Memory stays independent of zoom.
	const CanvasView view = has_video ? CanvasView{} : canvas;
	const double width = fit_w * view.zoom, height = fit_h * view.zoom;
	// Keep video aligned to the original integer frame origin.
	const double ox = draw_video ? (w2 - fit_w) / 2 : (w2 - width) * 0.5 + view.x - 0.5;
	const double oy = draw_video ? (h2 - fit_h) / 2 : (h2 - height) * 0.5 + view.y - 0.5;
	const double dx = width > 0 ? src_w / width : 0;
	const double dy = height > 0 ? src_h / height : 0;
	static std::vector<int> columns;
	columns.resize(w2);
	for (int x = 0; x < w2; ++x)
	{
		const double sx = (x - ox) * dx;
		columns[x] = dx > 0 && sx >= 0 && sx < src_w ? (int)sx : -1;
	}
	for (int y = 0; y < h2; ++y)
	{
		const double sy = (y - oy) * dy;
		const unsigned char* row = src_pixels && dy > 0 && sy >= 0 && sy < src_h
			? src_pixels + (size_t)sy * src_w * 4 : nullptr;
		for (int x = 0; x < w2; ++x)
		{
			const unsigned char cb = (((x / cell) + (y / cell)) & 1) ? 25 : 35;
			unsigned char a = 0;
			unsigned char sr = 0, sg = 0, sb = 0;
			if (row && columns[x] >= 0)
			{
				const unsigned char* p = row + (size_t)columns[x] * 4;
				if (draw_video)
				{
					sb = p[0]; sg = p[1]; sr = p[2]; a = p[3] ? p[3] : 255; // BGRA
				}
				else
				{
					sr = p[0]; sg = p[1]; sb = p[2]; a = p[3]; // RGBA
				}
			}
			if (raw_image)
			{
				dst[0] = sr;
				dst[1] = sg;
				dst[2] = sb;
				dst[3] = a;
				dst += 4;
				continue;
			}
			const unsigned char inv = 255 - a;
			dst[0] = (sb * a + cb * inv) / 255; // B
			dst[1] = (sg * a + cb * inv) / 255; // G
			dst[2] = (sr * a + cb * inv) / 255; // R
			dst[3] = 255;
			dst += 4;
		}
	}
}

static bool can_cut_canvas()
{
	return !is_generating.load() && !has_video && rgba && rgba2 && w2 > 0 && h2 > 0;
}

static void cut_to_canvas()
{
	if (!can_cut_canvas()) return;
	auto* pixels = (unsigned char*)malloc((size_t)w2 * h2 * 4);
	if (pixels) render_canvas(pixels, true);

	// A cancelled generation can leave a preview that isn't in history yet.
	if (!pixels || (unsaved_preview && !push_history(rgba, w, h)) || !push_history(pixels, w2, h2))
	{
		free(pixels);
		MessageBox(window, L"Could not store the canvas image in history.", L"Cut to canvas", MB_ICONERROR);
		return;
	}
	free(rgba);
	rgba = pixels;
	w = w2;
	h = h2;
	redraw();
}

static bool canvas_hit(POINT pt)
{
	return !has_video && disp_w > 0 && disp_h > 0 && pt.x >= 0 && pt.y >= 0 && pt.x < w2 && pt.y < h2;
}

static POINT mouse_point(LPARAM coords)
{
	return { (short)LOWORD(coords), (short)HIWORD(coords) };
}

int APIENTRY wWinMain(_In_ HINSTANCE hInstance, _In_opt_ HINSTANCE hPrevInstance, _In_ LPWSTR lpCmdLine, _In_ int nCmdShow)
{
	_wgetcwd(originalWorkingDir, MAX_PATH); // save original working dir at startup
	configure_cuda_dll_path();
	InitializeCriticalSection(&image_cs);
	InitializeCriticalSection(&log_cs);
	log_cs_inited = true;
	SetUnhandledExceptionFilter(crash_exception_handler);
	signal(SIGABRT, crash_abort_handler);
	CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);

	// Load settings from registry (generation resolution, textbox height, CPU/GPU options, and model selections)
	{
		HKEY hKey = nullptr;
		if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\mini-ai", 0, KEY_READ, &hKey) == ERROR_SUCCESS)
		{
			auto read_dword = [&](const wchar_t* name, DWORD& out) -> bool {
				DWORD size = sizeof(out), type = 0;
				return RegQueryValueExW(hKey, name, nullptr, &type, (BYTE*)&out, &size) == ERROR_SUCCESS && type == REG_DWORD;
			};
			DWORD val = 0;
			if (read_dword(L"GenWidth", val) && val >= 64 && val <= 8192)
				w2 = (int)val;
			if (read_dword(L"GenHeight", val) && val >= 64 && val <= 8192)
				h2 = (int)val;
			if (read_dword(L"TextHeight", val) && val >= 40 && val <= 800)
				text_height = (int)val;
			if (read_dword(L"OffloadToCPU", val))
				offload_to_cpu = val != 0;
			if (read_dword(L"TextEncodeCPU", val))
				is_text_encode_cpu = val != 0;
			if (read_dword(L"UseCPU", val))
				is_cpu = val != 0;
			if (read_dword(L"VaeTiling", val))
				tiling_enabled = val != 0;
			read_dword(L"LoraGenerate", lora::generate);
			read_dword(L"LoraEdit", lora::edit);
			read_dword(L"LoraVideo", lora::video);
			if (read_dword(L"Mode", val) && val <= (DWORD)MODE::VIDEO)
				mode = (MODE)val;
			if (read_dword(L"ImageModel", val) &&
				(val == (DWORD)IMAGE_MODEL::Z_IMAGE_TURBO || val == (DWORD)IMAGE_MODEL::FLUX2_KLEIN_9B ||
				 val == (DWORD)IMAGE_MODEL::QWEN_IMAGE_2_1 || val == (DWORD)IMAGE_MODEL::FLUX3_KLEIN ||
				 val == (DWORD)IMAGE_MODEL::MOSS_IMAGE))
				image_model = (IMAGE_MODEL)val;
			if (read_dword(L"EditModel", val) &&
				(val == (DWORD)EDIT_MODEL::FLUX2_KLEIN_9B || val == (DWORD)EDIT_MODEL::QWEN_IMAGE_2_1 ||
				 val == (DWORD)EDIT_MODEL::FLUX3_KLEIN || val == (DWORD)EDIT_MODEL::MOSS_IMAGE))
				edit_model = (EDIT_MODEL)val;
			if (read_dword(L"TextModel", val) && val >= (DWORD)TEXT_MODEL::QWEN_3_8 && val <= (DWORD)TEXT_MODEL::QWEN_3_VL)
				text_model = (TEXT_MODEL)val;
			if (read_dword(L"VideoModel", val))
			{
				if (val == (DWORD)VIDEO_MODEL::LTX_2_5)
					video_model = VIDEO_MODEL::LTX_2_5;
				else if (val == (DWORD)VIDEO_MODEL::MINIMAX_H3 || val == 3)
					video_model = VIDEO_MODEL::MINIMAX_H3;
			}
			if (read_dword(L"BatchCount", val) && (val == 1 || val == 4 || val == 8 || val == 16))
				batch_count = (int)val;
			// On upgrade, keep the preview setting of the last active mode.
			if (read_dword(L"PreviewInterval", val) ||
				read_dword(mode == MODE::VIDEO ? L"VideoPreviewInterval" : L"ImagePreviewInterval", val))
			{
				for (const auto& choice : preview_choices)
					if (val == (DWORD)choice.interval) preview_interval = choice.interval;
			}
			if (read_dword(L"VideoFPS", val) && val >= 1 && val <= 120)
				video_fps = (int)val;
			if (read_dword(L"VideoSeconds", val) && val >= 1 && val <= video_seconds_max)
				video_seconds = (int)val;
			wchar_t gpuBuf[128] = {};
			DWORD gpuSize = sizeof(gpuBuf), gpuType = 0;
			if (RegQueryValueExW(hKey, L"GpuDevice", nullptr, &gpuType, (BYTE*)gpuBuf, &gpuSize) == ERROR_SUCCESS && gpuType == REG_SZ)
			{
				char u8Gpu[128] = {};
				WideCharToMultiByte(CP_UTF8, 0, gpuBuf, -1, u8Gpu, sizeof(u8Gpu), nullptr, nullptr);
				selected_gpu_device = u8Gpu;
			}
			RegCloseKey(hKey);
		}
	}

	static bool exiting = false;
	static auto WndProc = [](HWND hWnd, UINT message, WPARAM wParam, LPARAM lParam) -> LRESULT {
		static bool panning = false;
		static POINT last_pan = {};
		auto repaint_canvas = [&]() {
			RECT area = { 0, 0, w2, h2 };
			InvalidateRect(hWnd, &area, FALSE);
		};
		switch (message)
		{
		case WM_SIZE:
		{
			if (!resize_fixed)
			{
				w2 = LOWORD(lParam);
				h2 = HIWORD(lParam) - text_height - get_settings_bar_height() - button_height - splitter_thickness - get_ref_container_height();
			}
			redraw();
		}
		break;
		case WM_APP + 1: // load video from path (LPARAM = wchar_t* allocated with malloc)
		{
			wchar_t* path = (wchar_t*)lParam;
			if (path)
			{
				if (load_video_file(path) && !wParam) // generated videos open stopped
					video_play();
				free(path);
				update_undo_redo_states();
			}
		}
		break;
		case WM_APP + 2: // media ready (LOADEDDATA/CANPLAY) — safe place for Play + resize
		{
			if (!g_mediaEngine || !has_video) break;
			if (video_autoplay)
			{
				g_mediaEngine->Play();
				video_autoplay = false;
			}
			// Always track native size in w/h (same as images keep pixel size in w/h)
			DWORD nw = 0, nh = 0;
			g_mediaEngine->GetNativeVideoSize(&nw, &nh);
			if (nw > 0 && nh > 0)
			{
				w = (int)nw;
				h = (int)nh;
				if (video_need_resize)
				{
					video_need_resize = false;
					resize_window_to_image();
				}
			}
			InvalidateRect(hWnd, NULL, FALSE);
		}
		break;
		case WM_APP + 3: // lightweight UI refresh after play/pause/end/error
			InvalidateRect(hWnd, NULL, FALSE);
			break;
		case WM_APP + 4: // thread-safe full redraw posted from background worker
			redraw();
			break;
		case WM_APP + 5: // Stream an Ask response without following the caret.
		{
			const wchar_t* text = reinterpret_cast<const wchar_t*>(lParam);
			if (wParam == (WPARAM)-1)
			{
				SetWindowText(hEdit, text);
				return 0;
			}

			DWORD start = 0, end = 0;
			SendMessage(hEdit, EM_GETSEL, (WPARAM)&start, (LPARAM)&end);
			const LRESULT first = SendMessage(hEdit, EM_GETFIRSTVISIBLELINE, 0, 0);
			const int length = GetWindowTextLength(hEdit);
			const int replaceFrom = (std::max)(0, length - (int)wParam);
			const LRESULT lines = SendMessage(hEdit, EM_GETLINECOUNT, 0, 0);
			// Include the preceding character's line in case the last word wraps.
			RECT dirty = {};
			GetClientRect(hEdit, &dirty);
			if (replaceFrom > 0)
			{
				const LRESULT pos = SendMessage(hEdit, EM_POSFROMCHAR, replaceFrom - 1, 0);
				const short y = static_cast<short>(HIWORD(pos));
				if (pos != -1 && y > 0)
					dirty.top = y;
			}
			SendMessage(hEdit, WM_SETREDRAW, FALSE, 0);
			SendMessage(hEdit, EM_SETSEL, replaceFrom, length);
			SendMessage(hEdit, EM_REPLACESEL, FALSE, (LPARAM)text);
			SendMessage(hEdit, EM_SETSEL, start, end);
			const LRESULT current = SendMessage(hEdit, EM_GETFIRSTVISIBLELINE, 0, 0);
			if (first != current)
				SendMessage(hEdit, EM_LINESCROLL, 0, first - current);
			SendMessage(hEdit, WM_SETREDRAW, TRUE, 0);
			if (lines != SendMessage(hEdit, EM_GETLINECOUNT, 0, 0))
				RedrawWindow(hEdit, nullptr, nullptr, RDW_INVALIDATE | RDW_FRAME);
			else if (dirty.top < dirty.bottom)
				InvalidateRect(hEdit, &dirty, FALSE);
			return 0;
		}
		case WM_DESTROY:
			exiting = true;
			KillTimer(hWnd, IDT_ANIM);
			KillTimer(hWnd, IDT_MEM);
			KillTimer(hWnd, IDT_VIDEO);
			save_settings(hWnd);
			for (auto& entry : history)
			{
				if (entry.data) free(entry.data);
			}
			history.clear();
			clear_ref_images();
			clear_video_player();
			PostQuitMessage(0);
			break;
		case WM_TIMER:
			if (wParam == IDT_ANIM)
			{
				if (!is_generating.load() && !cancel_request.load())
				{
					KillTimer(hWnd, IDT_ANIM);
				}
				else
				{
					// Only invalidate the image area for cheap animation updates
					RECT r = { 0, 0, w2, h2 };
					InvalidateRect(hWnd, &r, FALSE);
				}
			}
			else if (wParam == IDT_VIDEO)
			{
				if (has_video && !is_generating.load())
				{
					transfer_video_frame();
					RECT r = { 0, 0, w2, h2 };
					InvalidateRect(hWnd, &r, FALSE);
				}
			}
			else if (wParam == IDT_MEM)
			{
				// Refresh RAM/VRAM numbers in the title bar without a full redraw
				wchar_t mem_status[128] = {};
				get_memory_status_string(mem_status, 128);
				wchar_t text[1024] = {};
				const int percent = current_progress().percent;
				if (is_generating.load() && percent >= 0)
					_snwprintf(text, ARRAYSIZE(text), L"mini-ai %dx%dpx (%d%%) | %s", w2, h2, percent, mem_status);
				else
					_snwprintf(text, sizeof(text) / sizeof(wchar_t), L"mini-ai %dx%dpx | %s", w2, h2, mem_status);
				SetWindowText(hWnd, text);
			}
			break;
		case WM_ERASEBKGND:
			return 1;
		case WM_PAINT:
		{
			PAINTSTRUCT ps;
			HDC hdc = BeginPaint(hWnd, &ps);
			const auto progress = current_progress();

			// Single cached offscreen DIB + DC for everything we paint (image + refs + splitter)
			const int ref_h = get_ref_container_height();
			const int paint_h = h2 + ref_h + splitter_thickness;
			if (w2 <= 0 || paint_h <= 0)
			{
				EndPaint(hWnd, &ps);
				break;
			}

			static HDC cached_dc = nullptr;
			static HBITMAP cached_dib = nullptr;
			static HBITMAP cached_old_bmp = nullptr;
			static void* cached_bits = nullptr;
			static int cached_w = 0, cached_h = 0;

			const bool dib_resized = (!cached_dib || cached_w != w2 || cached_h != paint_h);
			if (dib_resized)
			{
				if (cached_dc && cached_old_bmp)
				{
					SelectObject(cached_dc, cached_old_bmp);
					cached_old_bmp = nullptr;
				}
				if (cached_dib)
				{
					DeleteObject(cached_dib);
					cached_dib = nullptr;
					cached_bits = nullptr;
				}
				if (!cached_dc)
					cached_dc = CreateCompatibleDC(hdc);

				BITMAPINFO bmi = {};
				bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
				bmi.bmiHeader.biWidth = w2;
				bmi.bmiHeader.biHeight = -paint_h;
				bmi.bmiHeader.biPlanes = 1;
				bmi.bmiHeader.biBitCount = 32;
				bmi.bmiHeader.biCompression = BI_RGB;
				cached_dib = CreateDIBSection(hdc, &bmi, DIB_RGB_COLORS, &cached_bits, nullptr, 0);
				if (cached_dib && cached_dc)
				{
					cached_old_bmp = (HBITMAP)SelectObject(cached_dc, cached_dib);
					cached_w = w2;
					cached_h = paint_h;
				}
				else
				{
					cached_w = 0;
					cached_h = 0;
				}
			}

			void* bits = cached_bits;
			HBITMAP hBmp = cached_dib;
			const bool need_lower_paint = dib_resized || (ps.rcPaint.bottom > h2);
			if (hBmp && bits && cached_dc)
			{
				// Checkerboard + image/video into the top h2 rows
				EnterCriticalSection(&image_cs);
				if (video_cs_inited) EnterCriticalSection(&video_cs);
				render_canvas((unsigned char*)bits, false);
				if (video_cs_inited) LeaveCriticalSection(&video_cs);
				LeaveCriticalSection(&image_cs);

				// Lightweight iridescent aurora, orbital progress halo, and stardust visualizer
				if ((is_generating.load() || cancel_request.load()) && !progress.downloading && h2 > 20 && w2 > 20)
				{
					draw_generation_visualizer((unsigned char*)bits, w2, h2, progress.percent, cancel_request.load());
				}
				else
				{
					g_gen_anim.active = false;
				}

				// Reuse the cached DC for GDI text / refs / splitter
				HDC memDC = cached_dc;
				SetBkMode(memDC, TRANSPARENT);

				auto draw_centered_text = [&](const wchar_t* status, int fontSize, COLORREF color, bool singleLine, int offsetY = 0)
				{
					HFONT hFont = CreateFont(fontSize, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
					HFONT hOld = (HFONT)SelectObject(memDC, hFont);
					RECT textRect = { 0, offsetY, w2, h2 + offsetY };

					if (singleLine)
					{
						RECT shadowRect = textRect;
						OffsetRect(&shadowRect, 2, 2);
						SetTextColor(memDC, RGB(10, 10, 10));
						DrawText(memDC, status, -1, &shadowRect, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
						SetTextColor(memDC, color);
						DrawText(memDC, status, -1, &textRect, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
					}
					else
					{
						RECT calcRect = textRect;
						DrawText(memDC, status, -1, &calcRect, DT_CENTER | DT_WORDBREAK | DT_NOPREFIX | DT_CALCRECT);
						int textHeight = calcRect.bottom - calcRect.top;
						int offset = (h2 - textHeight) / 2;
						textRect.top += offset;
						textRect.bottom = textRect.top + textHeight;
						RECT shadowRect = textRect;
						OffsetRect(&shadowRect, 2, 2);
						SetTextColor(memDC, RGB(10, 10, 10));
						DrawText(memDC, status, -1, &shadowRect, DT_CENTER | DT_WORDBREAK | DT_NOPREFIX);
						SetTextColor(memDC, color);
						DrawText(memDC, status, -1, &textRect, DT_CENTER | DT_WORDBREAK | DT_NOPREFIX);
					}

					SelectObject(memDC, hOld);
					DeleteObject(hFont);
				};

				if (cancel_request.load())
				{
					draw_centered_text(L"Stopping...", 64, RGB(255, 255, 255), true);
				}
				else if (is_generating.load())
				{
					const COLORREF white = RGB(255, 255, 255);
					if (progress.downloading)
						draw_centered_text(progress.label.c_str(), 22, white, false);
					else
					{
						const int labelSize = std::clamp(min(w2 / 15, h2 / 5), 14, 24);
						const int numberSize = std::clamp(min(w2 / 3, h2 / 2), 20, 64);
						const bool counted = progress.percent >= 0;
						if (counted)
						{
							wchar_t percent[16];
							swprintf_s(percent, L"%d%%", progress.percent);
							draw_centered_text(percent, numberSize, white, true, -labelSize / 2 - 2);
						}
						draw_centered_text(progress.label.c_str(), labelSize, white, true, counted ? numberSize / 2 + 2 : 0);
					}
				}
				else if (!final_errors.empty())
				{
					int cnt = MultiByteToWideChar(CP_UTF8, 0, final_errors.c_str(), -1, nullptr, 0);
					std::wstring wstr(cnt, 0);
					MultiByteToWideChar(CP_UTF8, 0, final_errors.c_str(), -1, wstr.data(), cnt);
					wchar_t status[4096] = {};
					_snwprintf(status, ARRAYSIZE(status), L"Errors:\n%s", wstr.c_str());
					draw_centered_text(status, 22, RGB(255, 255, 255), false);
				}
				else if (rgba == nullptr && !is_generating.load() && !has_video)
				{
					const wchar_t* status = L"The image will be generated here.\nOr drag and drop an image here.";
					draw_centered_text(status, 26, RGB(155, 155, 155), false);
				}

				auto darken_bg = [&](int height) {
					const float left = 0;
					const float right = (float)w2;
					const float bottom = (float)h2;
					const float top = (float)(h2 - height);
					const float corner = 50.0f;
					const float soft = 96.0f;
					const float opa = 140.0f;

					int x0 = (int)(left - soft - 1); if (x0 < 0) x0 = 0;
					int x1 = (int)(right + soft + 1); if (x1 >= w2) x1 = w2 - 1;
					int y0 = (int)(top - soft - 1); if (y0 < 0) y0 = 0;
					int y1 = (int)(bottom + soft + 1); if (y1 >= h2) y1 = h2 - 1;

					for (int yy = y0; yy <= y1; ++yy)
					{
						unsigned char* row = (unsigned char*)bits + ((size_t)yy * w2) * 4;
						for (int xx = x0; xx <= x1; ++xx)
						{
							float px = (float)xx + 0.5f;
							float py = (float)yy + 0.5f;
							float cx = 0.5f * (left + right);
							float cy = 0.5f * (top + bottom);
							float hx = 0.5f * (right - left) - corner;
							float hy = 0.5f * (bottom - top) - corner;
							float dx = fabsf(px - cx) - hx;
							float dy = fabsf(py - cy) - hy;
							float ax = dx > 0.f ? dx : 0.f;
							float ay = dy > 0.f ? dy : 0.f;
							float outside = sqrtf(ax * ax + ay * ay);
							float inside = fminf(fmaxf(dx, dy), 0.f);
							float dist = outside + inside - corner;
							float g;
							if (dist <= 0.f) g = 1.f;
							else if (dist >= soft) g = 0.f;
							else { float t = dist / soft; g = expf(-t * t * 4.0f); }
							if (g < (1.0f / 255.0f)) continue;
							const int alpha = (int)(g * opa);
							const int inv = 255 - alpha;
							unsigned char* p = row + xx * 4;
							p[0] = (unsigned char)((p[0] * inv) / 255);
							p[1] = (unsigned char)((p[1] * inv) / 255);
							p[2] = (unsigned char)((p[2] * inv) / 255);
						}
					}
				};

				if (!thinking_text.empty())
				{
					std::string clean = thinking_text;
					for (const char* tag : { "<think>", "</think>" })
					{
						size_t pos = 0;
						const size_t tag_len = strlen(tag);
						while ((pos = clean.find(tag, pos)) != std::string::npos)
							clean.erase(pos, tag_len);
					}
					while (!clean.empty() && (clean.front() == ' ' || clean.front() == '\n' || clean.front() == '\r'))
						clean.erase(clean.begin());

					int cnt = MultiByteToWideChar(CP_UTF8, 0, clean.c_str(), -1, nullptr, 0);
					std::wstring wstr(cnt > 1 ? cnt - 1 : 0, 0);
					if (cnt > 1)
						MultiByteToWideChar(CP_UTF8, 0, clean.c_str(), -1, wstr.data(), cnt);

					if (!wstr.empty())
					{
						const int pad = 10;
						const int label_h = 38;

						HFONT hLabelFont = CreateFont(34, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
						HFONT hBodyFont = CreateFont(32, 0, 0, 0, FW_NORMAL, TRUE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");

						HFONT hOldF = (HFONT)SelectObject(memDC, hBodyFont);
						RECT measure = { pad, 0, w2 - pad, 10000 };
						DrawText(memDC, wstr.c_str(), -1, &measure, DT_LEFT | DT_WORDBREAK | DT_NOPREFIX | DT_CALCRECT);
						int body_h = measure.bottom - measure.top;
						if (body_h < 16) body_h = 16;

						int think_h = pad + label_h + body_h + pad;
						if (think_h < 40) think_h = 40;
						if (think_h > h2) think_h = h2;
						const int top = h2 - think_h;

						darken_bg(think_h);

						SelectObject(memDC, hLabelFont);
						SetTextColor(memDC, RGB(140, 180, 255));
						RECT labelRc = { pad, top + 6, w2 - pad, top + 6 + label_h };
						DrawText(memDC, L"Thinking...", -1, &labelRc, DT_LEFT | DT_SINGLELINE | DT_NOPREFIX);

						SelectObject(memDC, hBodyFont);
						SetTextColor(memDC, RGB(210, 220, 240));
						RECT bodyRc = { pad, top + 6 + label_h, w2 - pad, h2 - 6 };
						DrawText(memDC, wstr.c_str(), -1, &bodyRc, DT_LEFT | DT_WORDBREAK | DT_NOPREFIX | DT_END_ELLIPSIS);

						SelectObject(memDC, hOldF);
						DeleteObject(hLabelFont);
						DeleteObject(hBodyFont);
					}
				}

				if (has_video && h2 > VIDEO_CTRL_H + 36)
				{
					// Single row: [Play/Pause] [Stop] ========seek========  time
					const int btn_w = 40;
					const int btn_gap = 6;
					const int margin = 14;
					const int side_pad = 12;
					const int seek_left_gap = 12;
					const int time_w = 78;

					int by = h2 - VIDEO_CTRL_H - margin;
					int bx = side_pad;
					btn_play_rect  = { bx, by, bx + btn_w, by + VIDEO_CTRL_H };
					bx += btn_w + btn_gap;
					btn_stop_rect  = { bx, by, bx + btn_w, by + VIDEO_CTRL_H };
					btn_pause_rect = { 0, 0, 0, 0 };

					const int seek_l = btn_stop_rect.right + seek_left_gap;
					const int seek_r = w2 - side_pad - time_w;
					const int track_h = VIDEO_SEEK_H;
					const int track_t = by + (VIDEO_CTRL_H - track_h) / 2;
					video_seek_rect = { seek_l, by + (VIDEO_CTRL_H - VIDEO_SEEK_HIT) / 2, seek_r, by + (VIDEO_CTRL_H - VIDEO_SEEK_HIT) / 2 + VIDEO_SEEK_HIT };

					darken_bg(VIDEO_CTRL_H);

					const int track_w = seek_r - seek_l;
					if (track_w > 8)
					{
						double dur = video_get_duration();
						double cur = video_get_current_time();
						float progress_u = 0.f;
						if (dur > 0.0) progress_u = (float)(cur / dur);
						if (progress_u < 0.f) progress_u = 0.f;
						if (progress_u > 1.f) progress_u = 1.f;
						const int fill_r = seek_l + (int)(progress_u * track_w + 0.5f);
						const int track_b = track_t + track_h;

						auto blend_row = [&](int xx, int yy, int r, int g, int b, int a)
						{
							if (xx < 0 || yy < 0 || xx >= w2 || yy >= h2) return;
							unsigned char* p = (unsigned char*)bits + ((size_t)yy * w2 + xx) * 4;
							const int inv = 255 - a;
							p[0] = (unsigned char)((b * a + p[0] * inv) / 255);
							p[1] = (unsigned char)((g * a + p[1] * inv) / 255);
							p[2] = (unsigned char)((r * a + p[2] * inv) / 255);
						};

						for (int yy = track_t; yy < track_b; ++yy)
							for (int xx = seek_l; xx < seek_r; ++xx)
								blend_row(xx, yy, 255, 255, 255, 55);
						for (int yy = track_t; yy < track_b; ++yy)
							for (int xx = seek_l; xx < fill_r; ++xx)
								blend_row(xx, yy, 90, 170, 255, 210);

						const float tcx = (float)fill_r;
						const float tcy = 0.5f * (track_t + track_b);
						const float trad = video_seeking ? 7.0f : 5.5f;
						const int x0 = (int)(tcx - trad - 1), x1 = (int)(tcx + trad + 1);
						const int y0 = (int)(tcy - trad - 1), y1 = (int)(tcy + trad + 1);
						for (int yy = y0; yy <= y1; ++yy)
							for (int xx = x0; xx <= x1; ++xx)
							{
								float dx = xx + 0.5f - tcx, dy = yy + 0.5f - tcy;
								float d2 = dx * dx + dy * dy;
								float g = expf(-d2 / (2.0f * (trad * 0.45f) * (trad * 0.45f)));
								if (g < 0.05f) continue;
								blend_row(xx, yy, 240, 245, 255, (int)(g * 240));
							}

						auto fmt_time = [](double sec, wchar_t* buf, size_t n)
						{
							if (sec < 0.0 || sec != sec) sec = 0.0;
							int total = (int)(sec + 0.5);
							_snwprintf(buf, n, L"%d:%02d", total / 60, total % 60);
						};
						wchar_t tcur[32] = {}, tdur[32] = {}, tlabel[64] = {};
						fmt_time(cur, tcur, 32);
						fmt_time(dur, tdur, 32);
						_snwprintf(tlabel, 64, L"%s/%s", tcur, tdur);
						SetTextColor(memDC, RGB(220, 220, 220));
						HFONT timeFont = CreateFont(20, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
						HFONT oldTime = (HFONT)SelectObject(memDC, timeFont);
						RECT timeRc = { seek_r + 4, by, w2 - side_pad, by + VIDEO_CTRL_H };
						DrawText(memDC, tlabel, -1, &timeRc, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
						SelectObject(memDC, oldTime);
						DeleteObject(timeFont);
					}

					auto draw_icon = [&](const RECT& rc, const wchar_t* icon) {
						SetTextColor(memDC, RGB(240, 240, 240));
						HFONT f = CreateFont(26, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe MDL2 Assets");
						HFONT oldF = (HFONT)SelectObject(memDC, f);
						DrawText(memDC, icon, -1, (RECT*)&rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
						SelectObject(memDC, oldF);
						DeleteObject(f);
					};
					draw_icon(btn_play_rect, video_playing ? L"\xE769" : L"\xE768");
					draw_icon(btn_stop_rect, L"\xE71A");
				}
				if (need_lower_paint)
				{
					if (get_ref_container_height() > 0)
					{
						RECT ref_rect = { 0, h2, w2, h2 + ref_h };

						// Subtle diagonal-hatch background (distinct from the main checkerboard)
						for (int y = h2; y < h2 + ref_h; ++y)
						{
							unsigned char* row = (unsigned char*)bits + ((size_t)y * w2) * 4;
							for (int x = 0; x < w2; ++x)
							{
								const bool stripe = (((x + y) % 10) == 0);
								const unsigned char v = stripe ? 32 : 16;
								row[0] = v;
								row[1] = v;
								row[2] = v;
								row[3] = 255;
								row += 4;
							}
						}

						static HFONT hRefHintFont = CreateFont(24, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
						static HPEN hRefPen = CreatePen(PS_SOLID, 3, RGB(120, 120, 120));
						static HBRUSH hBadgeBrush = CreateSolidBrush(RGB(180, 40, 40));
						static HFONT hXFont = CreateFont(14, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");

						if (reference_images.empty())
						{
							HFONT hOldFont = (HFONT)SelectObject(memDC, hRefHintFont);
							SetTextColor(memDC, RGB(120, 120, 120));
							DrawText(memDC, L"You can drop additional reference images here", -1, &ref_rect, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
							SelectObject(memDC, hOldFont);
						}
						else
						{
							int current_x = 8;
							const int margin = 8;
							const int target_h = ref_h - (margin * 2);

							for (size_t i = 0; i < reference_images.size(); ++i)
							{
								ReferenceImage& reference_image = reference_images[i];
								int target_w = (int)((float)reference_image.w * ((float)target_h / (float)reference_image.h));
								if (target_w <= 0) target_w = target_h;

								reference_image.render_rect = { current_x, h2 + margin, current_x + target_w, h2 + margin + target_h };
								reference_image.close_rect = { reference_image.render_rect.right - 18, reference_image.render_rect.top + 2, reference_image.render_rect.right - 2, reference_image.render_rect.top + 18 };

								if (!reference_image.thumb_rgba || reference_image.thumb_w != target_w || reference_image.thumb_h != target_h)
								{
									if (reference_image.thumb_rgba)
									{
										free(reference_image.thumb_rgba);
										reference_image.thumb_rgba = nullptr;
									}
									reference_image.thumb_w = 0;
									reference_image.thumb_h = 0;
									unsigned char* buf = (unsigned char*)malloc((size_t)target_w * target_h * 4);
									if (buf)
									{
										reference_image.thumb_rgba = stbir_resize_uint8_srgb(reference_image.rgba, reference_image.w, reference_image.h, 0, buf, target_w, target_h, 0, STBIR_RGBA);
										if (reference_image.thumb_rgba)
										{
											reference_image.thumb_w = target_w;
											reference_image.thumb_h = target_h;
										}
										else
										{
											free(buf);
										}
									}
								}
								if (reference_image.thumb_rgba)
								{
									struct BitmapInfoEx {
										BITMAPINFOHEADER hdr = {};
										DWORD rgbmask[3] = { 0x000000FF, 0x0000FF00, 0x00FF0000 };
									};
									BitmapInfoEx bi = {};
									bi.hdr.biSize = sizeof(BITMAPINFOHEADER);
									bi.hdr.biPlanes = 1;
									bi.hdr.biBitCount = 32;
									bi.hdr.biCompression = BI_BITFIELDS;
									bi.hdr.biWidth = target_w;
									bi.hdr.biHeight = -target_h;
									SetDIBitsToDevice(memDC, current_x, h2 + margin, target_w, target_h, 0, 0, 0, target_h, reference_image.thumb_rgba, (BITMAPINFO*)&bi, DIB_RGB_COLORS);
								}

								HPEN hOldPen = (HPEN)SelectObject(memDC, hRefPen);
								HBRUSH hOldBrush = (HBRUSH)SelectObject(memDC, GetStockObject(HOLLOW_BRUSH));
								Rectangle(memDC, reference_image.render_rect.left, reference_image.render_rect.top, reference_image.render_rect.right, reference_image.render_rect.bottom);
								SelectObject(memDC, hOldBrush);
								SelectObject(memDC, hOldPen);

								FillRect(memDC, &reference_image.close_rect, hBadgeBrush);

								SetTextColor(memDC, RGB(255, 255, 255));
								HFONT hOldF = (HFONT)SelectObject(memDC, hXFont);
								DrawText(memDC, L"\u2715", -1, &reference_image.close_rect, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
								SelectObject(memDC, hOldF);

								current_x += target_w + margin;
							}
						}
					}

					static HBRUSH hSplitterBrush = CreateSolidBrush(RGB(62, 62, 62));
					RECT splitter_rect = { 0, h2 + ref_h, w2, h2 + ref_h + splitter_thickness };
					FillRect(memDC, &splitter_rect, hSplitterBrush);
				}

				const int blit_h = need_lower_paint ? paint_h : h2;
				BitBlt(hdc, 0, 0, w2, blit_h, memDC, 0, 0, SRCCOPY);
			}

			// Video settings bar background (child controls are excluded so they don't flicker)
			if (get_settings_bar_height() > 0)
			{
				const int bar_y = h2 + ref_h + splitter_thickness + text_height;
				RECT bar_rect = { 0, bar_y, w2, bar_y + get_settings_bar_height() };
				const int saved_dc = SaveDC(hdc);
				for (HWND child : { hLblVideoFps, hCmbVideoFps, hLblVideoSeconds, hCmbVideoSeconds })
				{
					if (child && IsWindowVisible(child))
					{
						RECT crc = {};
						GetWindowRect(child, &crc);
						MapWindowPoints(NULL, hWnd, (POINT*)&crc, 2);
						ExcludeClipRect(hdc, crc.left, crc.top, crc.right, crc.bottom);
					}
				}
				HBRUSH hBarBrush = CreateSolidBrush(RGB(30, 30, 30));
				FillRect(hdc, &bar_rect, hBarBrush);
				DeleteObject(hBarBrush);
				RestoreDC(hdc, saved_dc);
			}

			EndPaint(hWnd, &ps);
		}
		break;

		case WM_COMMAND:
			if (LOWORD(wParam) == IDC_VIDEO_FPS_COMBO || LOWORD(wParam) == IDC_VIDEO_SECONDS_COMBO)
			{
				const bool is_fps = LOWORD(wParam) == IDC_VIDEO_FPS_COMBO;
				HWND hCombo = (HWND)lParam;
				int& value = is_fps ? video_fps : video_seconds;
				const int vmin = is_fps ? video_fps_min : video_seconds_min;
				const int vmax = is_fps ? video_fps_max : video_seconds_max;
				wchar_t text[32] = {};
				switch (HIWORD(wParam))
				{
				case CBN_SELCHANGE:
				{
					// Edit text is not updated yet during SELCHANGE, read the selected list item instead
					const LRESULT sel = SendMessage(hCombo, CB_GETCURSEL, 0, 0);
					if (sel != CB_ERR && SendMessage(hCombo, CB_GETLBTEXTLEN, sel, 0) < (LRESULT)ARRAYSIZE(text))
					{
						SendMessage(hCombo, CB_GETLBTEXT, sel, (LPARAM)text);
						const int v = _wtoi(text);
						if (v >= vmin && v <= vmax)
						{
							value = v;
							save_settings();
						}
					}
				}
				break;
				case CBN_EDITCHANGE:
				{
					// Custom value typed by the user, apply immediately when valid
					GetWindowText(hCombo, text, ARRAYSIZE(text));
					const int v = _wtoi(text);
					if (v >= vmin && v <= vmax)
						value = v;
				}
				break;
				case CBN_KILLFOCUS:
				{
					// Clamp and normalize the displayed text to the effective value
					GetWindowText(hCombo, text, ARRAYSIZE(text));
					int v = _wtoi(text);
					if (text[0] == 0) v = value;
					if (v < vmin) v = vmin;
					if (v > vmax) v = vmax;
					value = v;
					_snwprintf(text, ARRAYSIZE(text), L"%d", value);
					SetWindowText(hCombo, text);
					save_settings();
				}
				break;
				}
				break;
			}
			if (HIWORD(wParam) == BN_CLICKED || HIWORD(wParam) == 1)
			{
				switch (LOWORD(wParam))
				{
				case IDC_LOAD_BUTTON:
				case ID_ACCEL_LOAD:
					load_image();
					break;
				case IDC_SAVE_BUTTON:
				case ID_ACCEL_SAVE:
					save_image();
					break;
				case IDC_COPY_BUTTON:
					copy_image();
					break;
				case IDC_CLEAR_BUTTON:
					clear_video_player();
					if (rgba) { free(rgba); rgba = nullptr; }
					if (rgba2) { free(rgba2); rgba2 = nullptr; }
					push_history(nullptr, w, h);
					redraw();
					break;
				case IDC_GENERATE_BUTTON:
				case ID_ACCEL_GENERATE:
					generation();
					break;
				case IDC_UNDO_BUTTON:
					undo();
					break;
				case IDC_REDO_BUTTON:
					redo();
					break;
				}
			}
			break;

		case WM_KEYDOWN:
			if (GetKeyState(VK_CONTROL) & 0x8000)
			{
				if (wParam == 'V')
				{
					if (GetFocus() != hEdit) paste_image();
				}
				else if (wParam == 'Z')
				{
					if (GetFocus() != hEdit) undo();
				}
				else if (wParam == 'Y')
				{
					if (GetFocus() != hEdit) redo();
				}
			}
			break;

		case WM_CONTEXTMENU:
		{
			if ((HWND)wParam == window)
			{
				HMENU hMenu = CreatePopupMenu();
				AppendMenu(hMenu, MF_STRING, 1099, L"New image");
				AppendMenu(hMenu, MF_STRING, 1098, L"Reset canvas");
				AppendMenu(hMenu, MF_STRING | (can_cut_canvas() ? MF_ENABLED : MF_GRAYED), 1097, L"Cut to canvas");
				AppendMenu(hMenu, MF_STRING, 1100, L"Copy (Ctrl + C)");
				AppendMenu(hMenu, MF_STRING, 1101, L"Paste (Ctrl + V)");
				if (get_ref_container_height() > 0)
				{
					AppendMenu(hMenu, MF_STRING, 1102, L"Paste as reference image");
				}
				AppendMenu(hMenu, MF_STRING, 1103, L"Open output folder");

				AppendMenu(hMenu, MF_SEPARATOR, 0, NULL);

				enumerate_gpu_devices();
				HMENU hGPUMenu = CreatePopupMenu();
				AppendMenu(hGPUMenu, MF_STRING | (selected_gpu_device.empty() ? MF_CHECKED : 0), 5000, L"Auto");
				for (size_t i = 0; i < gpu_devices.size(); ++i)
				{
					UINT flags = MF_STRING | (selected_gpu_device == gpu_devices[i].name ? MF_CHECKED : 0);
					AppendMenu(hGPUMenu, flags, 5001 + (UINT_PTR)i, gpu_devices[i].display.c_str());
				}
				AppendMenu(hMenu, MF_POPUP | MF_STRING, (UINT_PTR)hGPUMenu, L"GPU device...");

				HMENU hCPUMenu = CreatePopupMenu();
				AppendMenu(hCPUMenu, MF_STRING | (offload_to_cpu ? MF_CHECKED : 0), 1104, L"Offload params to CPU");
				AppendMenu(hCPUMenu, MF_STRING | (is_text_encode_cpu ? MF_CHECKED : 0), 1105, L"Use CPU for text encode (slow)");
				AppendMenu(hCPUMenu, MF_STRING | (is_cpu ? MF_CHECKED : 0), 1106, L"Use CPU for everything (very slow)");
				AppendMenu(hCPUMenu, MF_STRING | (tiling_enabled ? MF_CHECKED : 0), 1108, L"Use VAE tiling");
				AppendMenu(hMenu, MF_POPUP | MF_STRING, (UINT_PTR)hCPUMenu, L"Options...");

				HMENU hBatchCountMenu = CreatePopupMenu();
				AppendMenu(hBatchCountMenu, MF_STRING | (batch_count == 1 ? MF_CHECKED : 0), 1111, L"1");
				AppendMenu(hBatchCountMenu, MF_STRING | (batch_count == 4 ? MF_CHECKED : 0), 1112, L"4");
				AppendMenu(hBatchCountMenu, MF_STRING | (batch_count == 8 ? MF_CHECKED : 0), 1113, L"8");
				AppendMenu(hBatchCountMenu, MF_STRING | (batch_count == 16 ? MF_CHECKED : 0), 1114, L"16");
				AppendMenu(hMenu, MF_POPUP | MF_STRING, (UINT_PTR)hBatchCountMenu, L"Batch  count...");

				constexpr int preview_base = 1120;
				if (mode != MODE::ASK) {
					HMENU previews = CreatePopupMenu();
					for (int i = 0; i < ARRAYSIZE(preview_choices); ++i) {
						const auto& choice = preview_choices[i];
						UINT flags = MF_STRING | (preview_interval == choice.interval ? MF_CHECKED : 0);
						AppendMenu(previews, flags, preview_base + i, choice.label);
					}
					AppendMenu(hMenu, MF_POPUP, (UINT_PTR)previews, L"Preview...");
				}

				HMENU hImageModelMenu = CreatePopupMenu();
				AppendMenu(hImageModelMenu, MF_STRING | (image_model == IMAGE_MODEL::Z_IMAGE_TURBO ? MF_CHECKED : 0), 1200, L"Z-Image Turbo");
				AppendMenu(hImageModelMenu, MF_STRING | (image_model == IMAGE_MODEL::FLUX2_KLEIN_9B ? MF_CHECKED : 0), 1210, L"Flux 2 Klein");
				AppendMenu(hImageModelMenu, MF_STRING | (image_model == IMAGE_MODEL::FLUX3_KLEIN ? MF_CHECKED : 0), 1212, L"Flux 3 Klein");
				AppendMenu(hImageModelMenu, MF_STRING | (image_model == IMAGE_MODEL::QWEN_IMAGE_2_1 ? MF_CHECKED : 0), 1230, L"Qwen Image 2.1");
				AppendMenu(hImageModelMenu, MF_STRING | (image_model == IMAGE_MODEL::MOSS_IMAGE ? MF_CHECKED : 0), 1250, L"MOSS Image");
				AppendMenu(hMenu, MF_POPUP | MF_STRING, (UINT_PTR)hImageModelMenu, L"Image generation model...");

				HMENU hEditModelMenu = CreatePopupMenu();
				AppendMenu(hEditModelMenu, MF_STRING | (edit_model == EDIT_MODEL::FLUX2_KLEIN_9B ? MF_CHECKED : 0), 1500, L"Flux 2 Klein");
				AppendMenu(hEditModelMenu, MF_STRING | (edit_model == EDIT_MODEL::FLUX3_KLEIN ? MF_CHECKED : 0), 1502, L"Flux 3 Klein");
				AppendMenu(hEditModelMenu, MF_STRING | (edit_model == EDIT_MODEL::QWEN_IMAGE_2_1 ? MF_CHECKED : 0), 1510, L"Qwen Image 2.1");
				AppendMenu(hEditModelMenu, MF_STRING | (edit_model == EDIT_MODEL::MOSS_IMAGE ? MF_CHECKED : 0), 1520, L"MOSS Image");
				AppendMenu(hMenu, MF_POPUP | MF_STRING, (UINT_PTR)hEditModelMenu, L"Image edit model...");

				HMENU hTextModelMenu = CreatePopupMenu();
				AppendMenu(hTextModelMenu, MF_STRING | (text_model == TEXT_MODEL::QWEN_3_VL ? MF_CHECKED : 0), 1300, L"Qwen 3 VL");
				AppendMenu(hTextModelMenu, MF_STRING | (text_model == TEXT_MODEL::QWEN_3_8 ? MF_CHECKED : 0), 1301, L"Qwen 3.8");
				AppendMenu(hTextModelMenu, MF_STRING | (text_model == TEXT_MODEL::GEMMA_4 ? MF_CHECKED : 0), 1310, L"Gemma 4");
				AppendMenu(hMenu, MF_POPUP | MF_STRING, (UINT_PTR)hTextModelMenu, L"Text generation model...");

				HMENU hVideoModelMenu = CreatePopupMenu();
				AppendMenu(hVideoModelMenu, MF_STRING | (video_model == VIDEO_MODEL::MINIMAX_H3 ? MF_CHECKED : 0), 1420, L"Minimax H3");
				AppendMenu(hVideoModelMenu, MF_STRING | (video_model == VIDEO_MODEL::LTX_2_5 ? MF_CHECKED : 0), 1410, L"LTX 2.5");
				AppendMenu(hMenu, MF_POPUP | MF_STRING, (UINT_PTR)hVideoModelMenu, L"Video generation model...");
				const DWORD available = lora::available(mode, lora::image_for_mode(), video_request_model());
				DWORD& selected = lora::selection(mode);
				if (available)
				{
					HMENU choices = CreatePopupMenu();
					for (int i = 0; i < ARRAYSIZE(lora::presets); ++i)
					{
						const auto& preset = lora::presets[i];
						if (!(available & preset.bit)) continue;
						AppendMenu(choices, MF_STRING | (selected & preset.bit ? MF_CHECKED : 0),
							lora::menu_base + i, preset.name);
					}
					AppendMenu(choices, MF_SEPARATOR, 0, nullptr);
					AppendMenu(choices, MF_STRING | (selected & available ? 0 : MF_GRAYED), lora::clear, L"Disable all");
					AppendMenu(hMenu, MF_POPUP, (UINT_PTR)choices, L"Lora...");
				}

				AppendMenu(hMenu, MF_SEPARATOR, 0, NULL);

				{
					int cw = w, ch = h;
					get_content_size(cw, ch);
					for (int i = 0; i < ARRAYSIZE(scale_presets); ++i)
					{
						wchar_t restext[32] = {};
						_snwprintf(restext, ARRAYSIZE(restext), L"%d%%", scale_presets[i]);
						UINT flags = MF_STRING;
						const float scale = float(scale_presets[i]) / 100.0f;
						if (int(cw * scale) == w2 && int(ch * scale) == h2)
						{
							flags |= MF_CHECKED;
						}
						AppendMenu(hMenu, flags, 2000 + i, restext);
					}
				}

				AppendMenu(hMenu, MF_SEPARATOR, 0, NULL);

				for (int i = 0; i < ARRAYSIZE(resolution_presets); ++i)
				{
					wchar_t restext[32] = {};
					_snwprintf(restext, ARRAYSIZE(restext), L"%dx%d px", resolution_presets[i].w, resolution_presets[i].h);
					UINT flags = MF_STRING;
					if (w2 == resolution_presets[i].w && h2 == resolution_presets[i].h)
					{
						flags |= MF_CHECKED;
					}
					AppendMenu(hMenu, flags, 3000 + i, restext);
				}
				AppendMenu(hMenu, MF_STRING, 1107, L"Resolution...");

				AppendMenu(hMenu, MF_SEPARATOR, 0, NULL);

				AppendMenu(hMenu, MF_STRING, 8000, L"About...");

				POINT pt;
				GetCursorPos(&pt);
				int selection = TrackPopupMenu(hMenu, TPM_RETURNCMD | TPM_NONOTIFY, pt.x, pt.y, 0, hWnd, NULL);

				if (selection == 1097) {
					cut_to_canvas();
				}
				else if (selection == 1098) {
					canvas = {};
					repaint_canvas();
				}
				else if (selection == 1099) { // New image
					clear_video_player();
					if (rgba) { free(rgba); rgba = nullptr; }
					if (rgba2) { free(rgba2); rgba2 = nullptr; }
					clear_ref_images();
					push_history(nullptr, w, h);
					redraw();
				}
				else if (selection == 1100) { // Copy
					copy_image();
				}
				else if (selection == 1101) { // Paste
					paste_image();
				}
				else if (selection == 1102) { // Paste as reference
					paste_image(true);
				}
				else if (selection == 1103) { // output folder
					wchar_t output_path[MAX_PATH] = {};
					_snwprintf(output_path, MAX_PATH, L"%s/output/", originalWorkingDir);
					ShellExecute(NULL, L"open", output_path, NULL, NULL, SW_SHOWNORMAL);
				}
				else if (selection == 1104) {
					offload_to_cpu = !offload_to_cpu;
				}
				else if (selection == 1105) {
					is_text_encode_cpu = !is_text_encode_cpu;
				}
				else if (selection == 1106) {
					is_cpu = !is_cpu;
				}
				else if (selection == 1108) {
					tiling_enabled = !tiling_enabled;
				}
				else if (selection == 1107) { // custom resolution
					int nw = w2, nh = h2;
					if (show_resolution_dialog(hWnd, nw, nh))
					{
						resize_fixed = true;
						w2 = nw;
						h2 = nh;
						redraw();
						resize_fixed = false;
					}
				}
				else if (selection == 1111) {
					batch_count = 1;
				}
				else if (selection == 1112) {
					batch_count = 4;
				}
				else if (selection == 1113) {
					batch_count = 8;
				}
				else if (selection == 1114) {
					batch_count = 16;
				}
				else if (selection >= preview_base && selection < preview_base + (int)ARRAYSIZE(preview_choices)) {
					preview_interval = preview_choices[selection - preview_base].interval;
				}
				else if (selection == lora::clear) {
					selected &= ~available;
				}
				else if (selection >= lora::menu_base && selection < lora::menu_base + (int)ARRAYSIZE(lora::presets)) {
					selected ^= lora::presets[selection - lora::menu_base].bit & available;
				}
				else if (selection == 1200) {
					image_model = IMAGE_MODEL::Z_IMAGE_TURBO;
				}
				else if (selection == 1210) {
					image_model = IMAGE_MODEL::FLUX2_KLEIN_9B;
				}
				else if (selection == 1212) {
					image_model = IMAGE_MODEL::FLUX3_KLEIN;
				}
				else if (selection == 1230) {
					image_model = IMAGE_MODEL::QWEN_IMAGE_2_1;
				}
				else if (selection == 1250) {
					image_model = IMAGE_MODEL::MOSS_IMAGE;
				}
				else if (selection == 1300) {
					text_model = TEXT_MODEL::QWEN_3_VL;
				}
				else if (selection == 1301) {
					text_model = TEXT_MODEL::QWEN_3_8;
				}
				else if (selection == 1310) {
					text_model = TEXT_MODEL::GEMMA_4;
				}
				else if (selection == 1410) {
					video_model = VIDEO_MODEL::LTX_2_5;
				}
				else if (selection == 1420) {
					video_model = VIDEO_MODEL::MINIMAX_H3;
				}
				else if (selection == 1500) {
					edit_model = EDIT_MODEL::FLUX2_KLEIN_9B;
				}
				else if (selection == 1502) {
					edit_model = EDIT_MODEL::FLUX3_KLEIN;
				}
				else if (selection == 1510) {
					edit_model = EDIT_MODEL::QWEN_IMAGE_2_1;
				}
				else if (selection == 1520) {
					edit_model = EDIT_MODEL::MOSS_IMAGE;
				}
				else if (selection == 8000) // about
				{
					MessageBox(hWnd, L"Created by: Turánszki János\nhttps://github.com/turanszkij/mini-ai\n\nOpen source libraries used:\n- llama\n- stable-diffusion.cpp\n- stb_image.h\n- stb_image_write.h\n- stb_image_resize2.h\n", L"Mini-AI", MB_OK | MB_ICONINFORMATION);
				}
				else if (selection == 5000) // GPU device: Auto
				{
					selected_gpu_device.clear();
				}
				else if (selection >= 5001 && selection < 6000) // GPU device selection
				{
					size_t idx = (size_t)(selection - 5001);
					if (idx < gpu_devices.size())
					{
						selected_gpu_device = gpu_devices[idx].name;
					}
				}
				else if (selection >= 3000) // resolution selection
				{
					resize_fixed = true;
					selection -= 3000;
					if (selection >= 0 && selection < ARRAYSIZE(resolution_presets))
					{
						w2 = resolution_presets[selection].w;
						h2 = resolution_presets[selection].h;
						redraw();
					}
					resize_fixed = false;
				}
				else if (selection >= 2000) // resolution scale selection
				{
					resize_fixed = true;
					selection -= 2000;
					if (selection >= 0 && selection < ARRAYSIZE(scale_presets))
					{
						int cw = w, ch = h;
						get_content_size(cw, ch);
						const float scale = float(scale_presets[selection]) / 100.0f;
						w2 = int(cw * scale);
						h2 = int(ch * scale);
						if (w2 < 1) w2 = 1;
						if (h2 < 1) h2 = 1;
						redraw();
					}
					resize_fixed = false;
				}

				if (selection != 0)
					save_settings(hWnd);

				DestroyMenu(hMenu);
				return 0;
			}
			break;
		}

		case WM_CTLCOLOREDIT:
		{
			HDC hdcEdit = (HDC)wParam;
			SetTextColor(hdcEdit, RGB(220, 220, 220));
			SetBkColor(hdcEdit, RGB(30, 30, 30));
			static HBRUSH hEditBg = CreateSolidBrush(RGB(30, 30, 30));
			return (INT_PTR)hEditBg;
		}
		break;

		case WM_CTLCOLORBTN:
		{
			HDC hdcEdit = (HDC)wParam;
			SetTextColor(hdcEdit, RGB(220, 220, 220));
			SetBkColor(hdcEdit, RGB(30, 30, 30));
			static HBRUSH hEditBg = CreateSolidBrush(RGB(30, 30, 30));
			return (INT_PTR)hEditBg;
		}
		break;

		case WM_CTLCOLORSTATIC:
		case WM_CTLCOLORLISTBOX:
		{
			HDC hdcCtl = (HDC)wParam;
			SetTextColor(hdcCtl, RGB(220, 220, 220));
			SetBkColor(hdcCtl, RGB(30, 30, 30));
			static HBRUSH hCtlBg = CreateSolidBrush(RGB(30, 30, 30));
			return (INT_PTR)hCtlBg;
		}
		break;

		case WM_DROPFILES:
		{
			HDROP hdrop = (HDROP)wParam;
			POINT pt;
			DragQueryPoint(hdrop, &pt);

			UINT filecount = DragQueryFile(hdrop, 0xFFFFFFFF, nullptr, 0);
			assert(filecount != 0);

			const bool is_ref_area = (pt.y > h2) && (pt.y < h2 + get_ref_container_height());

			for (UINT i = 0; i < filecount; ++i)
			{
				wchar_t wfilename[1024] = {};
				UINT res = DragQueryFile(hdrop, i, wfilename, ARRAYSIZE(wfilename));
				if (res == 0)
				{
					assert(0);
					continue;
				}
				char filename[MAX_PATH] = {};
				WideCharToMultiByte(CP_UTF8, 0, wfilename, -1, filename, MAX_PATH, nullptr, nullptr);

				if (is_ref_area)
				{
					int rw = 0, rh = 0, rc = 0;
					unsigned char* rrgba = load_image_file(filename, &rw, &rh, &rc);
					if (rrgba)
					{
						ReferenceImage reference_image;
						reference_image.rgba = rrgba;
						reference_image.w = rw;
						reference_image.h = rh;
						reference_images.push_back(reference_image);
					}
				}
				else
				{
					if (is_video_extension(wfilename))
					{
						// Snapshot current still + path into history, then load async
						// (loading Media Engine inside DROPFILES + sync callbacks can hang)
						push_history(rgba, w, h, false, 0, wfilename);
						size_t pathChars = wcslen(wfilename) + 1;
						wchar_t* pathCopy = (wchar_t*)malloc(pathChars * sizeof(wchar_t));
						if (pathCopy)
						{
							wcscpy_s(pathCopy, pathChars, wfilename);
							PostMessage(hWnd, WM_APP + 1, 0, (LPARAM)pathCopy);
						}
						SetForegroundWindow(hWnd);
					}
					else
					{
						clear_video_player();
						if (rgba)
						{
							free(rgba);
							rgba = nullptr;
						}
						if (rgba2)
						{
							free(rgba2);
							rgba2 = nullptr;
						}
						rgba = load_image_file(filename, &w, &h, &c);
						if (rgba) push_history(rgba, w, h);
						resize_window_to_image();
					}
				}
			}

			SetForegroundWindow(hWnd);
			redraw();
		}
		break;

		case WM_NOTIFY:
		{
			NMHDR* pNmhdr = (NMHDR*)lParam;
			if (pNmhdr->code == BCN_DROPDOWN && pNmhdr->idFrom == IDC_GENERATE_BUTTON)
			{
				HMENU hMenu = CreatePopupMenu();
				AppendMenu(hMenu, MF_STRING | (mode == MODE::IMAGE_GENERATE ? MF_CHECKED : 0), 101, L"Generate image");
				AppendMenu(hMenu, MF_STRING | (mode == MODE::IMAGE_EDIT ? MF_CHECKED : 0), 102, L"Edit image");
				AppendMenu(hMenu, MF_STRING | (mode == MODE::ASK ? MF_CHECKED : 0), 103, L"Ask anything");
				AppendMenu(hMenu, MF_STRING | (mode == MODE::VIDEO ? MF_CHECKED : 0), 104, L"Generate video");

				RECT rc;
				GetWindowRect(hBtnGenerate, &rc);
				int selection = TrackPopupMenu(hMenu, TPM_RETURNCMD | TPM_NONOTIFY, rc.left, rc.bottom, 0, hWnd, NULL);

				switch (selection)
				{
				default:
				case 101:
					mode = MODE::IMAGE_GENERATE;
					break;
				case 102:
					mode = MODE::IMAGE_EDIT;
					break;
				case 103:
					mode = MODE::ASK;
					break;
				case 104:
					mode = MODE::VIDEO;
					break;
				}

				if (selection != 0)
					save_settings(hWnd);

				DestroyMenu(hMenu);

				if (IsZoomed(hWnd))
				{
					// Window size is fixed when maximized: refit the image area to the (possibly changed) bottom layout
					RECT crc = {};
					GetClientRect(hWnd, &crc);
					w2 = crc.right;
					h2 = crc.bottom - text_height - get_settings_bar_height() - button_height - splitter_thickness - get_ref_container_height();
					if (h2 < 1) h2 = 1;
				}

				redraw();
				return 0;
			}
		}
		break;

		case WM_MOUSEWHEEL:
		{
			POINT pt = mouse_point(lParam);
			ScreenToClient(hWnd, &pt);
			if (!canvas_hit(pt)) return DefWindowProc(hWnd, message, wParam, lParam);
			canvas.zoom_at(pt, GET_WHEEL_DELTA_WPARAM(wParam));
			repaint_canvas();
			return 0;
		}
		case WM_MBUTTONDOWN:
			if (!is_dragging && !video_seeking && canvas_hit(mouse_point(lParam)))
			{
				last_pan = mouse_point(lParam);
				SetCapture(hWnd);
				panning = GetCapture() == hWnd;
				if (panning) SetCursor(LoadCursor(NULL, IDC_SIZEALL));
			}
			return 0;
		case WM_MBUTTONUP:
			if (panning) ReleaseCapture();
			return 0;
		case WM_CAPTURECHANGED:
			if (panning)
			{
				panning = false;
				SetCursor(LoadCursor(NULL, IDC_ARROW));
			}
			return 0;
		case WM_LBUTTONDOWN:
		{
			if (panning) return 0;
			int mouse_x = LOWORD(lParam);
			int mouse_y = HIWORD(lParam);

			// Video overlay controls (seek / play-pause / stop)
			if (has_video)
			{
				POINT pt = { mouse_x, mouse_y };
				if (PtInRect(&video_seek_rect, pt))
				{
					video_seeking = true;
					SetCapture(hWnd);
					video_seek_from_x(mouse_x);
					InvalidateRect(hWnd, NULL, FALSE);
					return 0;
				}
				if (PtInRect(&btn_play_rect, pt))
				{
					if (video_playing) video_pause();
					else video_play();
					InvalidateRect(hWnd, NULL, FALSE);
					return 0;
				}
				if (PtInRect(&btn_stop_rect, pt))
				{
					video_stop();
					InvalidateRect(hWnd, NULL, FALSE);
					return 0;
				}
			}

			// Check clicks inside reference image close rect to delete items
			if (mouse_y >= h2 && mouse_y < h2 + get_ref_container_height())
			{
				for (size_t i = 0; i < reference_images.size(); ++i)
				{
					if (PtInRect(&reference_images[i].close_rect, POINT{ mouse_x, mouse_y }))
					{
						if (reference_images[i].rgba) free(reference_images[i].rgba);
						if (reference_images[i].thumb_rgba) free(reference_images[i].thumb_rgba);
						reference_images.erase(reference_images.begin() + i);
						redraw();
						break;
					}
				}
			}

			if (mouse_y >= h2 + get_ref_container_height() && mouse_y <= h2 + get_ref_container_height() + splitter_thickness)
			{
				is_dragging = true;
				SetCapture(hWnd);
			}
		}
		break;

		case WM_LBUTTONUP:
			if (video_seeking)
			{
				video_seeking = false;
				video_seek_preview = -1.0;
				ReleaseCapture();
				InvalidateRect(hWnd, NULL, FALSE);
			}
			if (is_dragging)
			{
				is_dragging = false;
				ReleaseCapture();
				redraw();
			}
			break;

		case WM_MOUSEMOVE:
		{
			if (panning)
			{
				const POINT pt = mouse_point(lParam);
				canvas.x += pt.x - last_pan.x;
				canvas.y += pt.y - last_pan.y;
				last_pan = pt;
				repaint_canvas();
				return 0;
			}
			int mouse_x = LOWORD(lParam);
			int mouse_y = HIWORD(lParam);

			if (video_seeking)
			{
				video_seek_from_x(mouse_x);
				InvalidateRect(hWnd, NULL, FALSE);
			}
			else if (is_dragging)
			{
				RECT rc;
				GetClientRect(hWnd, &rc);
				int proposed_height = rc.bottom - button_height - get_settings_bar_height() - mouse_y - (splitter_thickness / 2);
				if (proposed_height > 40 && proposed_height < (rc.bottom - 100 - button_height - get_settings_bar_height() - get_ref_container_height()))
				{
					text_height = proposed_height;
					w2 = rc.right;
					h2 = rc.bottom - text_height - get_settings_bar_height() - button_height - splitter_thickness - get_ref_container_height();
					redraw();
				}
			}
		}
		break;

		case WM_SETCURSOR:
		{
			POINT pt;
			GetCursorPos(&pt);
			ScreenToClient(hWnd, &pt);
			if (is_dragging || (pt.y >= h2 + get_ref_container_height() && pt.y <= h2 + get_ref_container_height() + splitter_thickness))
			{
				SetCursor(LoadCursor(NULL, IDC_SIZENS));
				return TRUE;
			}
		}
		// no break after WM_SETCURSOR by intention!

		default:
			return DefWindowProc(hWnd, message, wParam, lParam);
		}
		return 0;
	};

	SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
	WNDCLASSEXW wcex = {};
	wcex.cbSize = sizeof(WNDCLASSEX);
	wcex.style = CS_HREDRAW | CS_VREDRAW;
	wcex.lpfnWndProc = WndProc;
	wcex.cbClsExtra = 0;
	wcex.cbWndExtra = 0;
	wcex.hInstance = hInstance;
	wcex.hCursor = LoadCursor(nullptr, IDC_ARROW);
	wcex.hbrBackground = NULL;
	wcex.lpszMenuName = NULL;
	wcex.lpszClassName = L"mini-ai";
	wcex.hIcon = LoadIcon(hInstance, MAKEINTRESOURCE(IDI_APPICON));
	wcex.hIconSm = LoadIcon(hInstance, MAKEINTRESOURCE(IDI_APPICON));
	RegisterClassEx(&wcex);

	RECT wr = { 0, 0, w2, h2 + get_ref_container_height() + splitter_thickness + text_height + get_settings_bar_height() + button_height };
	DWORD window_style = WS_OVERLAPPEDWINDOW;
	AdjustWindowRect(&wr, window_style, FALSE);
	int window_width = wr.right - wr.left;
	int window_height = wr.bottom - wr.top;

	window = CreateWindow(L"mini-ai", L"mini-ai", WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, 0, window_width, window_height, nullptr, nullptr, NULL, nullptr);

	hEdit = CreateWindow(L"EDIT", NULL, WS_CHILD | WS_VISIBLE | WS_BORDER | ES_LEFT | ES_MULTILINE | ES_AUTOVSCROLL | ES_WANTRETURN | WS_VSCROLL, 0, 0, 0, 0, window, NULL, hInstance, NULL);

	hBtnLoad = CreateWindow(L"BUTTON", L"\xE8B7", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 0, 0, 0, 0, window, (HMENU)IDC_LOAD_BUTTON, hInstance, NULL);
	hBtnSave = CreateWindow(L"BUTTON", L"\xE74E", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 0, 0, 0, 0, window, (HMENU)IDC_SAVE_BUTTON, hInstance, NULL);
	hBtnCopy = CreateWindow(L"BUTTON", L"\xE8C8", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 0, 0, 0, 0, window, (HMENU)IDC_COPY_BUTTON, hInstance, NULL);
	hBtnClear = CreateWindow(L"BUTTON", L"\xE74D", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 0, 0, 0, 0, window, (HMENU)IDC_CLEAR_BUTTON, hInstance, NULL);
	hBtnGenerate = CreateWindow(L"BUTTON", L"", WS_CHILD | WS_VISIBLE | BS_SPLITBUTTON, 0, 0, 0, 0, window, (HMENU)IDC_GENERATE_BUTTON, hInstance, NULL);
	hBtnUndo = CreateWindow(L"BUTTON", L"\xE7A7", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 0, 0, 0, 0, window, (HMENU)IDC_UNDO_BUTTON, hInstance, NULL);
	hBtnRedo = CreateWindow(L"BUTTON", L"\xE7A6", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 0, 0, 0, 0, window, (HMENU)IDC_REDO_BUTTON, hInstance, NULL);

	HFONT hFont = CreateFont(34, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, ANSI_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, DEFAULT_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Arial");
	SendMessage(hEdit, WM_SETFONT, (WPARAM)hFont, TRUE);

	HFONT hIconFont = CreateFont(24, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe MDL2 Assets");
	SendMessage(hBtnLoad, WM_SETFONT, (WPARAM)hIconFont, TRUE);
	SendMessage(hBtnSave, WM_SETFONT, (WPARAM)hIconFont, TRUE);
	SendMessage(hBtnCopy, WM_SETFONT, (WPARAM)hIconFont, TRUE);
	SendMessage(hBtnClear, WM_SETFONT, (WPARAM)hIconFont, TRUE);
	SendMessage(hBtnUndo, WM_SETFONT, (WPARAM)hIconFont, TRUE);
	SendMessage(hBtnRedo, WM_SETFONT, (WPARAM)hIconFont, TRUE);
	HFONT hGenFont = CreateFont(32, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI Symbol");
	SendMessage(hBtnGenerate, WM_SETFONT, (WPARAM)hGenFont, TRUE);

	// Video settings bar (visible only in video mode): editable dropdowns for framerate and length
	hSettingsFont = CreateFont(20, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
	hLblVideoFps = CreateWindow(L"STATIC", L"FPS:", WS_CHILD | SS_LEFT | SS_CENTERIMAGE, 0, 0, 0, 0, window, NULL, hInstance, NULL);
	hCmbVideoFps = CreateWindow(L"COMBOBOX", NULL, WS_CHILD | WS_TABSTOP | WS_VSCROLL | CBS_DROPDOWN | CBS_AUTOHSCROLL, 0, 0, 100, 300, window, (HMENU)IDC_VIDEO_FPS_COMBO, hInstance, NULL);
	hLblVideoSeconds = CreateWindow(L"STATIC", L"Seconds:", WS_CHILD | SS_LEFT | SS_CENTERIMAGE, 0, 0, 0, 0, window, NULL, hInstance, NULL);
	hCmbVideoSeconds = CreateWindow(L"COMBOBOX", NULL, WS_CHILD | WS_TABSTOP | WS_VSCROLL | CBS_DROPDOWN | CBS_AUTOHSCROLL, 0, 0, 100, 300, window, (HMENU)IDC_VIDEO_SECONDS_COMBO, hInstance, NULL);
	for (HWND ctl : { hLblVideoFps, hCmbVideoFps, hLblVideoSeconds, hCmbVideoSeconds })
	{
		SendMessage(ctl, WM_SETFONT, (WPARAM)hSettingsFont, TRUE);
	}
	auto init_video_combo = [](HWND hCombo, const int* presets, int count, int value, int max_digits) {
		wchar_t text[32] = {};
		for (int i = 0; i < count; ++i)
		{
			_snwprintf(text, ARRAYSIZE(text), L"%d", presets[i]);
			SendMessage(hCombo, CB_ADDSTRING, 0, (LPARAM)text);
		}
		SendMessage(hCombo, CB_LIMITTEXT, max_digits, 0);
		// Only allow digits in the editable part
		COMBOBOXINFO cbi = {};
		cbi.cbSize = sizeof(cbi);
		if (GetComboBoxInfo(hCombo, &cbi) && cbi.hwndItem)
		{
			SetWindowLongPtr(cbi.hwndItem, GWL_STYLE, GetWindowLongPtr(cbi.hwndItem, GWL_STYLE) | ES_NUMBER);
		}
		_snwprintf(text, ARRAYSIZE(text), L"%d", value);
		SetWindowText(hCombo, text);
	};
	init_video_combo(hCmbVideoFps, video_fps_presets, ARRAYSIZE(video_fps_presets), video_fps, 3);
	init_video_combo(hCmbVideoSeconds, video_seconds_presets, ARRAYSIZE(video_seconds_presets), video_seconds, 2);

	auto AddToolTip = [](HWND hwndParent, HWND hwndTarget, const wchar_t* text) {
		static HWND hwndTT = NULL;
		if (hwndTT == NULL)
		{
			hwndTT = CreateWindowEx(
				WS_EX_TOPMOST,
				TOOLTIPS_CLASSW,
				NULL,
				WS_POPUP | TTS_NOPREFIX | TTS_ALWAYSTIP,
				CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT,
				hwndParent,
				NULL,
				GetModuleHandle(NULL),
				NULL
			);
			SetWindowPos(hwndTT, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
		}

		TOOLINFOW ti = {};
		ti.cbSize = sizeof(ti);
		ti.uFlags = TTF_SUBCLASS | TTF_IDISHWND; // TTF_SUBCLASS makes Windows automatically handle mouse tracking!
		ti.hwnd = hwndParent;
		ti.uId = (UINT_PTR)hwndTarget;
		ti.lpszText = const_cast<wchar_t*>(text);

		SendMessage(hwndTT, TTM_ADDTOOLW, 0, (LPARAM)&ti);
	};
	AddToolTip(window, hBtnLoad, L"Load Image (Ctrl+O)");
	AddToolTip(window, hBtnSave, L"Save Image (Ctrl+S)");
	AddToolTip(window, hBtnCopy, L"Copy Image to Clipboard (Ctrl+C)");
	AddToolTip(window, hBtnClear, L"Clear image and start over");
	AddToolTip(window, hBtnUndo, L"Previous image");
	AddToolTip(window, hBtnRedo, L"Next image");
	AddToolTip(window, hBtnGenerate, L"Generate Image from Prompt (Ctrl+Enter). If there is already an image, it will be used as input to generation");
	AddToolTip(window, hCmbVideoFps, L"Video framerate (frames per second). Pick a preset or type a custom value (1-120)");
	AddToolTip(window, hCmbVideoSeconds, L"Seconds to generate in one pass (1-60). An open video is kept at the beginning.");

	update_undo_redo_states();

	// Restore window position / maximized state after children exist so WM_SIZE can layout them
	resize_fixed = true;
	bool placement_applied = false;
	{
		HKEY hKey = nullptr;
		if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\mini-ai", 0, KEY_READ, &hKey) == ERROR_SUCCESS)
		{
			WINDOWPLACEMENT wp = {};
			DWORD size = sizeof(wp), type = 0;
			if (RegQueryValueExW(hKey, L"WindowPlacement", nullptr, &type, (BYTE*)&wp, &size) == ERROR_SUCCESS && type == REG_BINARY && size == sizeof(wp) && wp.length == sizeof(wp))
			{
				int screenL = GetSystemMetrics(SM_XVIRTUALSCREEN);
				int screenT = GetSystemMetrics(SM_YVIRTUALSCREEN);
				int screenR = screenL + GetSystemMetrics(SM_CXVIRTUALSCREEN);
				int screenB = screenT + GetSystemMetrics(SM_CYVIRTUALSCREEN);
				RECT& r = wp.rcNormalPosition;
				if (r.right > screenL && r.left < screenR && r.bottom > screenT && r.top < screenB)
				{
					// Keep maximized if that was the last state; otherwise normal
					if (wp.showCmd == SW_SHOWMINIMIZED)
						wp.showCmd = SW_SHOWNORMAL;
					else if (wp.showCmd != SW_SHOWMAXIMIZED)
						wp.showCmd = SW_SHOWNORMAL;
					SetWindowPlacement(window, &wp);
					placement_applied = true;
				}
			}
			RegCloseKey(hKey);
		}
	}
	resize_fixed = false;

	// SW_SHOWDEFAULT can undo maximized state from SetWindowPlacement — avoid it when placement was applied
	if (placement_applied)
		ShowWindow(window, SW_SHOW);
	else
		ShowWindow(window, SW_SHOWDEFAULT);

	// Ensure children are laid out (placement's WM_SIZE may have run before fonts/tooltips; redraw is safe now)
	redraw();

	DragAcceptFiles(window, TRUE);

	// Periodically refresh RAM/VRAM in the title bar (~1 Hz)
	SetTimer(window, IDT_MEM, 1000, NULL);

	BOOL darkmode = TRUE;
	DwmSetWindowAttribute(window, DWMWA_USE_IMMERSIVE_DARK_MODE, &darkmode, sizeof(darkmode));
	SetWindowTheme(hBtnLoad, L"DarkMode_Explorer", NULL);
	SetWindowTheme(hBtnSave, L"DarkMode_Explorer", NULL);
	SetWindowTheme(hBtnCopy, L"DarkMode_Explorer", NULL);
	SetWindowTheme(hBtnClear, L"DarkMode_Explorer", NULL);
	SetWindowTheme(hBtnUndo, L"DarkMode_Explorer", NULL);
	SetWindowTheme(hBtnRedo, L"DarkMode_Explorer", NULL);
	SetWindowTheme(hBtnGenerate, L"DarkMode_Explorer", NULL);
	SetWindowTheme(hEdit, L"DarkMode_Explorer", NULL);
	SetWindowTheme(hCmbVideoFps, L"DarkMode_CFD", NULL);
	SetWindowTheme(hCmbVideoSeconds, L"DarkMode_CFD", NULL);

	// keyboard shortcuts
	ACCEL accels[] = {
		{ FCONTROL | FVIRTKEY, 'O', ID_ACCEL_LOAD },
		{ FCONTROL | FVIRTKEY, 'S', ID_ACCEL_SAVE },
		{ FCONTROL | FVIRTKEY, VK_RETURN, ID_ACCEL_GENERATE }
	};
	HACCEL hAccel = CreateAcceleratorTable(accels, ARRAYSIZE(accels));

	// Load prompt from prompt.txt if available:
	_snwprintf(promptPath, MAX_PATH, L"%s/prompt.txt", originalWorkingDir);
	std::string prompt;
	std::ifstream file(promptPath, std::ios::binary | std::ios::ate);
	if (file.is_open())
	{
		size_t dataSize = (size_t)file.tellg();
		file.seekg((std::streampos)0);
		prompt.resize(dataSize + 1, 0);
		file.read((char*)prompt.data(), dataSize);
		file.close();

		int cnt = MultiByteToWideChar(CP_UTF8, 0, prompt.c_str(), -1, nullptr, 0);
		std::wstring wstr(cnt, 0);
		MultiByteToWideChar(CP_UTF8, 0, prompt.c_str(), -1, wstr.data(), cnt);
		SetWindowText(hEdit, wstr.c_str());
	}
	else
	{
		SetWindowText(hEdit, L"A beautiful mountain landscape...");
	}

	MSG msg = {};
	while (!exiting && GetMessage(&msg, NULL, 0, 0))
	{
		// Wheel messages can target the focused edit control even over the canvas.
		if (msg.message == WM_MOUSEWHEEL && IsChild(window, msg.hwnd))
		{
			POINT pt = mouse_point(msg.lParam);
			ScreenToClient(window, &pt);
			if (canvas_hit(pt)) msg.hwnd = window;
		}
		if (!TranslateAccelerator(window, hAccel, &msg))
		{
			TranslateMessage(&msg);
			DispatchMessage(&msg);
		}
	}

	DestroyAcceleratorTable(hAccel);

	EnterCriticalSection(&image_cs);
	if (rgba)  free(rgba);
	if (rgba2) free(rgba2);
	rgba = nullptr;
	rgba2 = nullptr;
	LeaveCriticalSection(&image_cs);
	DeleteCriticalSection(&image_cs);

	clear_video_player();
	if (video_cs_inited)
	{
		DeleteCriticalSection(&video_cs);
		video_cs_inited = false;
	}
	g_dxgiManager.Reset();
	g_d3dDevice.Reset();
	g_d3dContext.Reset();

	return 0;
}
