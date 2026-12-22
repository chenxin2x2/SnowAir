#include "pch.h"
#include "OneOcrEngine.h"
#include "PluginPaths.h"
#include "../Util.h"
#include "../RunLog.h"

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <vector>
#include <algorithm>
#include <winrt/Windows.System.Threading.h>

namespace {

// ---------- oneocr.dll 公开逆向 C ABI（x64）----------
struct OneOcrImg {
	int32_t type;            // 3 = BGRA (4 bytes/pixel)
	int32_t width;
	int32_t height;
	int32_t reserved;
	int64_t step_size;       // stride in bytes (= width * 4)
	const uint8_t* data_ptr;
};
static_assert(sizeof(OneOcrImg) == 32, "OneOcrImg ABI size mismatch");

struct OneOcrBBox {
	float x1, y1;
	float x2, y2;
	float x3, y3;
	float x4, y4;
};
static_assert(sizeof(OneOcrBBox) == 32, "OneOcrBBox ABI size mismatch");

// Windows 11 截图工具 oneocr.onemodel 固定解密密钥（公开已知常量）
constexpr const char* kOneOcrModelKey = "kj)TGtrK>f]b[Piow.gU+nC@s\"\"\"\"\"\"4";
constexpr int64_t kMaxRecognitionLines = 1000;
constexpr int kMinDim = 50;
constexpr int kPadTargetDim = 64;
constexpr int kMaxDim = 10000;
constexpr float kMaxCoord = 100000.f;
// 空闲延迟回收时长：3 分钟内再次识别直接复用热引擎，避免反复冷启动；
// 超过 3 分钟无调用再彻底释放 DLL 与模型，把内存还给系统。
constexpr ULONGLONG kIdleReleaseMs = 180'000;

struct Api {
	int64_t(*createInitOptions)(int64_t* outOpts){ nullptr };
	int64_t(*setUseModelDelayLoad)(int64_t opts, char flag){ nullptr };
	int64_t(*createPipeline)(const char* modelPath, const char* key, int64_t initOpts, int64_t* outPipe){ nullptr };
	int64_t(*createProcessOptions)(int64_t* outOpts){ nullptr };
	int64_t(*setMaxLineCount)(int64_t opts, int64_t maxLines){ nullptr };
	int64_t(*runPipeline)(int64_t pipe, const OneOcrImg* img, int64_t procOpts, int64_t* outResult){ nullptr };
	int64_t(*getLineCount)(int64_t result, int64_t* outCount){ nullptr };
	int64_t(*getLine)(int64_t result, int64_t index, int64_t* outLine){ nullptr };
	int64_t(*getLineContent)(int64_t line, const char** outUtf8){ nullptr };
	int64_t(*getLineBoundingBox)(int64_t line, const OneOcrBBox** outBox){ nullptr };
	void(*releaseResult)(int64_t result){ nullptr };
	void(*releaseInitOptions)(int64_t opts){ nullptr };
	void(*releasePipeline)(int64_t pipe){ nullptr };
	void(*releaseProcessOptions)(int64_t opts){ nullptr };
};

std::mutex g_mtx;
HMODULE g_mod{ nullptr };
Api g_api{};
int64_t g_initOpts{ 0 };
int64_t g_pipeline{ 0 };
int64_t g_procOpts{ 0 };
std::atomic<bool> g_poisoned{ false };
std::atomic<ULONGLONG> g_lastUsedTick{ 0 };
std::atomic<unsigned> g_idleTimerGen{ 0 };

std::mutex g_probeMtx;
bool g_probed{ false };
std::wstring g_detectedDir;

bool hasOneOcrFiles(const std::filesystem::path& dir)
{
	std::error_code ec;
	return std::filesystem::is_regular_file(dir / L"oneocr.dll", ec)
		&& std::filesystem::is_regular_file(dir / L"oneocr.onemodel", ec);
}

// 用 Windows 官方 AppModel API（kernel32.dll 导出，无需管理员权限）查询已安装的 UWP/MSIX 包路径
void collectPackageDirs(const wchar_t* familyName, std::vector<std::filesystem::path>& out)
{
	HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
	if (!k32) return;
	using FnGetPkgs = LONG(WINAPI*)(PCWSTR, UINT32*, PWSTR*, UINT32*, WCHAR*);
	using FnGetPath = LONG(WINAPI*)(PCWSTR, UINT32*, PWSTR);
	auto fnGetPkgs = reinterpret_cast<FnGetPkgs>(GetProcAddress(k32, "GetPackagesByPackageFamily"));
	auto fnGetPath = reinterpret_cast<FnGetPath>(GetProcAddress(k32, "GetPackagePathByFullName"));
	if (!fnGetPkgs || !fnGetPath) return;

	UINT32 count = 0, bufLen = 0;
	LONG rc = fnGetPkgs(familyName, &count, nullptr, &bufLen, nullptr);
	if (rc != ERROR_INSUFFICIENT_BUFFER || count == 0 || bufLen == 0) return;

	std::vector<PWSTR> names(count);
	std::vector<WCHAR> buf(bufLen);
	rc = fnGetPkgs(familyName, &count, names.data(), &bufLen, buf.data());
	if (rc != ERROR_SUCCESS) return;

	for (UINT32 i = 0; i < count; ++i) {
		if (!names[i]) continue;
		UINT32 pathLen = 0;
		if (fnGetPath(names[i], &pathLen, nullptr) != ERROR_INSUFFICIENT_BUFFER || pathLen == 0)
			continue;
		std::wstring path(pathLen, L'\0');
		if (fnGetPath(names[i], &pathLen, path.data()) == ERROR_SUCCESS) {
			while (!path.empty() && path.back() == L'\0') path.pop_back();
			if (!path.empty()) out.emplace_back(path);
		}
	}
}

std::wstring probeOneOcrDir()
{
	// 1) 用户手动放到插件目录或 exe 同目录的 oneocr 文件夹优先（便于 Win10 / 自定义版本使用）
	const auto pluginDir = PluginPaths::root() / L"oneocr";
	if (hasOneOcrFiles(pluginDir)) return pluginDir.wstring();

	wchar_t exeBuf[MAX_PATH]{};
	if (GetModuleFileNameW(nullptr, exeBuf, MAX_PATH) > 0) {
		const auto exeOneOcr = std::filesystem::path(exeBuf).parent_path() / L"oneocr";
		if (hasOneOcrFiles(exeOneOcr)) return exeOneOcr.wstring();
	}

	// 2) Windows 11 自带「截图工具」(Microsoft.ScreenSketch)
	std::vector<std::filesystem::path> pkgDirs;
	collectPackageDirs(L"Microsoft.ScreenSketch_8wekyb3d8bbwe", pkgDirs);
	for (const auto& pkg : pkgDirs) {
		if (hasOneOcrFiles(pkg / L"SnippingTool")) return (pkg / L"SnippingTool").wstring();
		if (hasOneOcrFiles(pkg)) return pkg.wstring();
	}

	// 3) Windows 11 自带「照片」(Microsoft.Windows.Photos) 兜底
	pkgDirs.clear();
	collectPackageDirs(L"Microsoft.Windows.Photos_8wekyb3d8bbwe", pkgDirs);
	for (const auto& pkg : pkgDirs) {
		if (hasOneOcrFiles(pkg)) return pkg.wstring();
		if (hasOneOcrFiles(pkg / L"OneOCR")) return (pkg / L"OneOCR").wstring();
	}
	return {};
}

std::wstring getOneOcrDirCached()
{
	std::lock_guard<std::mutex> lock(g_probeMtx);
	if (!g_probed) {
		g_detectedDir = probeOneOcrDir();
		g_probed = true;
		if (!g_detectedDir.empty())
			RunLog::info(L"oneocr: detected at " + g_detectedDir);
	}
	return g_detectedDir;
}

std::string widePathToNativeAnsi(const std::wstring& wpath)
{
	// 优先取 8.3 短路径（纯 ASCII），避免含中文用户名时 oneocr.dll 内部 fopen 失败
	wchar_t shortBuf[MAX_PATH]{};
	const DWORD nShort = GetShortPathNameW(wpath.c_str(), shortBuf, MAX_PATH);
	const std::wstring& use = (nShort > 0 && nShort < MAX_PATH) ? std::wstring(shortBuf, nShort) : wpath;
	const int n = WideCharToMultiByte(CP_ACP, 0, use.data(), (int)use.size(), nullptr, 0, nullptr, nullptr);
	if (n <= 0) return {};
	std::string out((size_t)n, '\0');
	WideCharToMultiByte(CP_ACP, 0, use.data(), (int)use.size(), out.data(), n, nullptr, nullptr);
	return out;
}

std::wstring utf8ToW(const char* s)
{
	if (!s || !*s) return {};
	const int len = (int)std::strlen(s);
	const int n = MultiByteToWideChar(CP_UTF8, 0, s, len, nullptr, 0);
	if (n <= 0) return {};
	std::wstring out((size_t)n, L'\0');
	MultiByteToWideChar(CP_UTF8, 0, s, len, out.data(), n);
	return out;
}

// ---------- SEH 隔离辅助（函数内不含需 C++ 栈展开的对象）----------
struct NativeInitArgs {
	const Api* api;
	const char* modelPath;
	const char* key;
	int64_t* initOpts;
	int64_t* pipeline;
	int64_t* procOpts;
	int64_t code;
};

int callNativeInit(NativeInitArgs* a)
{
	__try {
		a->code = a->api->createInitOptions(a->initOpts);
		if (a->code != 0) return 1;
		a->code = a->api->setUseModelDelayLoad(*a->initOpts, 0);
		if (a->code != 0) return 2;
		a->code = a->api->createPipeline(a->modelPath, a->key, *a->initOpts, a->pipeline);
		if (a->code != 0) return 3;
		a->code = a->api->createProcessOptions(a->procOpts);
		if (a->code != 0) return 4;
		a->code = a->api->setMaxLineCount(*a->procOpts, kMaxRecognitionLines);
		if (a->code != 0) return 5;
		return 0;
	}
	__except (EXCEPTION_EXECUTE_HANDLER) {
		return -1;
	}
}

struct NativeRunArgs {
	const Api* api;
	int64_t pipeline;
	int64_t procOpts;
	const OneOcrImg* img;
	int64_t* outResult;
	int64_t code;
};

int callNativeRun(NativeRunArgs* a)
{
	__try {
		a->code = a->api->runPipeline(a->pipeline, a->img, a->procOpts, a->outResult);
		return 0;
	}
	__except (EXCEPTION_EXECUTE_HANDLER) {
		return -1;
	}
}

void releaseLocked()
{
	if (!g_poisoned.load(std::memory_order_relaxed)) {
		if (g_procOpts && g_api.releaseProcessOptions) g_api.releaseProcessOptions(g_procOpts);
		if (g_pipeline && g_api.releasePipeline) g_api.releasePipeline(g_pipeline);
		if (g_initOpts && g_api.releaseInitOptions) g_api.releaseInitOptions(g_initOpts);
		g_procOpts = 0;
		g_pipeline = 0;
		g_initOpts = 0;
		if (g_mod) {
			FreeLibrary(g_mod);
			g_mod = nullptr;
		}
		g_api = Api{};
	}
}

bool ensureEngine(std::wstring& err)
{
	if (g_pipeline) return true;
	const std::wstring dir = getOneOcrDirCached();
	if (dir.empty()) {
		err = L"未检测到 Windows 11 OneOCR（oneocr.dll / oneocr.onemodel）";
		return false;
	}

	const std::filesystem::path dirPath(dir);
	const std::wstring dllPath = (dirPath / L"oneocr.dll").wstring();
	const std::wstring modelPath = (dirPath / L"oneocr.onemodel").wstring();

	// LOAD_WITH_ALTERED_SEARCH_PATH：自动从 oneocr.dll 同目录加载其依赖的 onnxruntime.dll，
	// 不会污染进程全局的 DLL 搜索路径。
	HMODULE mod = LoadLibraryExW(dllPath.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
	if (!mod) {
		err = L"加载 oneocr.dll 失败（错误码 " + std::to_wstring(GetLastError()) + L"）";
		return false;
	}

	auto sym = [&](const char* name) { return GetProcAddress(mod, name); };
	Api api{};
	api.createInitOptions = (decltype(api.createInitOptions))sym("CreateOcrInitOptions");
	api.setUseModelDelayLoad = (decltype(api.setUseModelDelayLoad))sym("OcrInitOptionsSetUseModelDelayLoad");
	api.createPipeline = (decltype(api.createPipeline))sym("CreateOcrPipeline");
	api.createProcessOptions = (decltype(api.createProcessOptions))sym("CreateOcrProcessOptions");
	api.setMaxLineCount = (decltype(api.setMaxLineCount))sym("OcrProcessOptionsSetMaxRecognitionLineCount");
	api.runPipeline = (decltype(api.runPipeline))sym("RunOcrPipeline");
	api.getLineCount = (decltype(api.getLineCount))sym("GetOcrLineCount");
	api.getLine = (decltype(api.getLine))sym("GetOcrLine");
	api.getLineContent = (decltype(api.getLineContent))sym("GetOcrLineContent");
	api.getLineBoundingBox = (decltype(api.getLineBoundingBox))sym("GetOcrLineBoundingBox");
	api.releaseResult = (decltype(api.releaseResult))sym("ReleaseOcrResult");
	api.releaseInitOptions = (decltype(api.releaseInitOptions))sym("ReleaseOcrInitOptions");
	api.releasePipeline = (decltype(api.releasePipeline))sym("ReleaseOcrPipeline");
	api.releaseProcessOptions = (decltype(api.releaseProcessOptions))sym("ReleaseOcrProcessOptions");

	if (!api.createInitOptions || !api.setUseModelDelayLoad || !api.createPipeline
		|| !api.createProcessOptions || !api.setMaxLineCount || !api.runPipeline
		|| !api.getLineCount || !api.getLine || !api.getLineContent
		|| !api.getLineBoundingBox || !api.releaseResult) {
		FreeLibrary(mod);
		err = L"oneocr.dll 导出符号不兼容";
		return false;
	}

	const std::string modelAnsi = widePathToNativeAnsi(modelPath);
	if (modelAnsi.empty()) {
		FreeLibrary(mod);
		err = L"oneocr.onemodel 路径转换失败";
		return false;
	}

	const ULONGLONG initT0 = GetTickCount64();
	int64_t initOpts = 0, pipeline = 0, procOpts = 0;
	NativeInitArgs args{ &api, modelAnsi.c_str(), kOneOcrModelKey, &initOpts, &pipeline, &procOpts, 0 };
	const int rc = callNativeInit(&args);
	if (rc == -1) {
		g_poisoned.store(true, std::memory_order_relaxed);
		err = L"OneOCR 初始化崩溃（已拦截）";
		RunLog::error(L"oneocr: init crashed");
		return false;
	}
	if (rc != 0) {
		if (procOpts && api.releaseProcessOptions) api.releaseProcessOptions(procOpts);
		if (pipeline && api.releasePipeline) api.releasePipeline(pipeline);
		if (initOpts && api.releaseInitOptions) api.releaseInitOptions(initOpts);
		FreeLibrary(mod);
		err = L"OneOCR 管线初始化失败（阶段 " + std::to_wstring(rc)
			+ L"，代码 " + std::to_wstring(args.code) + L"）";
		RunLog::error(L"oneocr: " + err);
		return false;
	}

	g_mod = mod;
	g_api = api;
	g_initOpts = initOpts;
	g_pipeline = pipeline;
	g_procOpts = procOpts;
	RunLog::info(L"oneocr: init ok cost=" + std::to_wstring(GetTickCount64() - initT0) + L"ms");
	return true;
}

void scheduleIdleCheck()
{
	const unsigned gen = ++g_idleTimerGen;
	try {
		winrt::Windows::System::Threading::ThreadPoolTimer::CreateTimer(
			[gen](const winrt::Windows::System::Threading::ThreadPoolTimer&) {
				if (g_idleTimerGen.load(std::memory_order_relaxed) != gen) return;
				OneOcrEngine::releaseIfIdle();
			},
			std::chrono::milliseconds(kIdleReleaseMs + 5000));
	}
	catch (...) {
	}
}

} // namespace

bool OneOcrEngine::isAvailable()
{
	if (g_poisoned.load(std::memory_order_relaxed)) return false;
	return !getOneOcrDirCached().empty();
}

std::wstring OneOcrEngine::detectedDir()
{
	return getOneOcrDirCached();
}

OcrResult OneOcrEngine::recognize(int w, int h, const BYTE* bgra)
{
	OcrResult r;
	r.engineUsed = OcrEngineKind::OneOcr;
	if (w <= 0 || h <= 0 || !bgra) {
		r.error = L"图片为空";
		return r;
	}
	if (g_poisoned.load(std::memory_order_relaxed)) {
		r.error = L"OneOCR 引擎此前崩溃过，已停用";
		r.engineUnavailable = true;
		return r;
	}

	g_lastUsedTick.store(GetTickCount64(), std::memory_order_relaxed);
	std::lock_guard<std::mutex> lock(g_mtx);
	std::wstring err;
	if (!ensureEngine(err)) {
		r.error = err;
		r.engineUnavailable = true;
		return r;
	}

	// 处理尺寸限制：oneocr.dll 要求宽/高都在 [50, 10000] 范围内。
	// 小图（如单行词条）用左上角像素色补边到 64px，坐标还原时扣回 pad；超大图等比缩小。
	const BYTE* srcPtr = bgra;
	int sw = w, sh = h;
	int padX = 0, padY = 0;
	float invScale = 1.f;
	std::vector<BYTE> tmpBuf;

	if (w > kMaxDim || h > kMaxDim) {
		const float f = (std::min)((float)kMaxDim / (float)w, (float)kMaxDim / (float)h);
		sw = (std::max)(kMinDim, (int)std::floor((float)w * f));
		sh = (std::max)(kMinDim, (int)std::floor((float)h * f));
		tmpBuf = Util::scaleBGRA(bgra, w, h, sw, sh);
		if (!tmpBuf.empty()) {
			srcPtr = tmpBuf.data();
			invScale = (float)w / (float)sw;
		}
		else {
			sw = w; sh = h;
		}
	}
	else if (w < kMinDim || h < kMinDim) {
		sw = (std::max)(w, kPadTargetDim);
		sh = (std::max)(h, kPadTargetDim);
		padX = (sw - w) / 2;
		padY = (sh - h) / 2;
		tmpBuf.resize((size_t)sw * (size_t)sh * 4);
		const BYTE fillB = bgra[0], fillG = bgra[1], fillR = bgra[2];
		for (size_t i = 0; i < (size_t)sw * (size_t)sh; ++i) {
			tmpBuf[i * 4 + 0] = fillB;
			tmpBuf[i * 4 + 1] = fillG;
			tmpBuf[i * 4 + 2] = fillR;
			tmpBuf[i * 4 + 3] = 0xFF;
		}
		for (int y = 0; y < h; ++y) {
			std::memcpy(tmpBuf.data() + ((size_t)(y + padY) * (size_t)sw + (size_t)padX) * 4,
				bgra + (size_t)y * (size_t)w * 4, (size_t)w * 4);
		}
		srcPtr = tmpBuf.data();
	}

	OneOcrImg img{};
	img.type = 3; // BGRA
	img.width = sw;
	img.height = sh;
	img.reserved = 0;
	img.step_size = (int64_t)sw * 4;
	img.data_ptr = srcPtr;

	int64_t ocrResult = 0;
	NativeRunArgs runArgs{ &g_api, g_pipeline, g_procOpts, &img, &ocrResult, 0 };
	if (callNativeRun(&runArgs) == -1) {
		g_poisoned.store(true, std::memory_order_relaxed);
		g_pipeline = 0;
		r.error = L"OneOCR 推理崩溃（已拦截）";
		r.engineUnavailable = true;
		return r;
	}
	if (runArgs.code != 0 || ocrResult == 0) {
		r.error = L"OneOCR 识别失败（代码 " + std::to_wstring(runArgs.code) + L"）";
		r.engineUnavailable = true;
		return r;
	}

	int64_t lineCount = 0;
	if (g_api.getLineCount(ocrResult, &lineCount) == 0 && lineCount > 0) {
		std::wstring joined;
		for (int64_t i = 0; i < lineCount && i < kMaxRecognitionLines; ++i) {
			int64_t lineHandle = 0;
			if (g_api.getLine(ocrResult, i, &lineHandle) != 0 || !lineHandle) continue;

			const char* contentPtr = nullptr;
			if (g_api.getLineContent(lineHandle, &contentPtr) != 0 || !contentPtr) continue;
			std::wstring text = utf8ToW(contentPtr);
			while (!text.empty() && (text.back() == L'\r' || text.back() == L'\n')) text.pop_back();
			if (text.empty()) continue;

			const OneOcrBBox* box = nullptr;
			if (g_api.getLineBoundingBox(lineHandle, &box) != 0 || !box) continue;

			const float xs[4]{ box->x1, box->x2, box->x3, box->x4 };
			const float ys[4]{ box->y1, box->y2, box->y3, box->y4 };
			bool finite = true;
			for (int k = 0; k < 4; ++k) {
				if (!std::isfinite(xs[k]) || !std::isfinite(ys[k])
					|| xs[k] < -kMaxCoord || ys[k] < -kMaxCoord
					|| xs[k] > kMaxCoord || ys[k] > kMaxCoord) {
					finite = false;
					break;
				}
			}
			if (!finite) continue;

			// 规范四点顺时针序（与 LwPpOcrEngine 保持同一套几何口径：左上→右上→右下→左下）
			float nqx[4]{}, nqy[4]{};
			int start = 0;
			for (int k = 1; k < 4; ++k)
				if (xs[k] + ys[k] < xs[start] + ys[start]) start = k;
			{
				float tmpX[4], tmpY[4];
				for (int k = 0; k < 4; ++k) {
					tmpX[k] = xs[(start + k) & 3];
					tmpY[k] = ys[(start + k) & 3];
				}
				const float area = (tmpX[1] - tmpX[0]) * (tmpY[3] - tmpY[0])
					- (tmpY[1] - tmpY[0]) * (tmpX[3] - tmpX[0]);
				for (int k = 0; k < 4; ++k) {
					nqx[k] = (area >= 0.f) ? tmpX[k] : tmpX[(4 - k) & 3];
					nqy[k] = (area >= 0.f) ? tmpY[k] : tmpY[(4 - k) & 3];
				}
			}
			auto edgePairLen = [&](int shift) {
				int a = shift & 3, b = (shift + 1) & 3, c = (shift + 2) & 3, d = (shift + 3) & 3;
				return std::hypot(nqx[b] - nqx[a], nqy[b] - nqy[a])
					+ std::hypot(nqx[c] - nqx[d], nqy[c] - nqy[d]);
			};
			if (edgePairLen(1) > edgePairLen(0)) {
				const float tx = nqx[0], ty = nqy[0];
				for (int k = 0; k < 3; ++k) { nqx[k] = nqx[k + 1]; nqy[k] = nqy[k + 1]; }
				nqx[3] = tx; nqy[3] = ty;
			}
			float dirX = (nqx[1] - nqx[0]) + (nqx[2] - nqx[3]);
			float dirY = (nqy[1] - nqy[0]) + (nqy[2] - nqy[3]);
			if (dirX < 0.f) {
				std::swap(nqx[0], nqx[2]); std::swap(nqy[0], nqy[2]);
				std::swap(nqx[1], nqx[3]); std::swap(nqy[1], nqy[3]);
				dirX = -dirX; dirY = -dirY;
			}
			const float angle = std::atan2(dirY, dirX);
			const float lineW = 0.5f * (
				std::hypot(nqx[1] - nqx[0], nqy[1] - nqy[0])
				+ std::hypot(nqx[2] - nqx[3], nqy[2] - nqy[3]));
			const float lineH = 0.5f * (
				std::hypot(nqx[3] - nqx[0], nqy[3] - nqy[0])
				+ std::hypot(nqx[2] - nqx[1], nqy[2] - nqy[1]));
			const bool vertical = std::fabs(angle) > 1.02f;
			const bool rotated = !vertical && lineH > 1.f && lineW > lineH * 1.2f
				&& std::fabs(angle) > 0.026f;

			// 换算回原图坐标（扣掉小图补边 / 还原大图缩放）
			OcrRegion reg;
			reg.text = text;
			reg.vertical = vertical;
			reg.rotated = rotated;
			reg.angle = angle;
			float minX = 1e9f, minY = 1e9f, maxX = -1e9f, maxY = -1e9f;
			for (int k = 0; k < 4; ++k) {
				const float ox = std::clamp((nqx[k] - (float)padX) * invScale, 0.f, (float)w);
				const float oy = std::clamp((nqy[k] - (float)padY) * invScale, 0.f, (float)h);
				reg.quadX[k] = ox;
				reg.quadY[k] = oy;
				minX = (std::min)(minX, ox);
				minY = (std::min)(minY, oy);
				maxX = (std::max)(maxX, ox);
				maxY = (std::max)(maxY, oy);
			}
			if (rotated) {
				reg.x = minX;
				reg.y = minY;
				reg.w = (std::max)(2.f, maxX - minX);
				reg.h = (std::max)(2.f, maxY - minY);
			}
			else {
				reg.x = minX;
				reg.y = minY;
				reg.w = (std::max)(2.f, maxX - minX);
				reg.h = (std::max)(2.f, maxY - minY);
			}
			r.regions.push_back(std::move(reg));
			if (!joined.empty()) joined += L'\n';
			joined += text;
		}
		r.text = std::move(joined);
		r.ok = !r.regions.empty();
	}

	g_api.releaseResult(ocrResult);
	g_lastUsedTick.store(GetTickCount64(), std::memory_order_relaxed);
	if (!r.ok && r.error.empty()) r.error = L"OneOCR 未识别到文字";
	return r;
}

void OneOcrEngine::release()
{
	++g_idleTimerGen;
	if (g_poisoned.load(std::memory_order_relaxed)) return;
	std::lock_guard<std::mutex> lock(g_mtx);
	releaseLocked();
}

void OneOcrEngine::releaseIfIdle()
{
	if (g_poisoned.load(std::memory_order_relaxed)) return;
	std::unique_lock<std::mutex> lock(g_mtx, std::try_to_lock);
	if (!lock.owns_lock()) return;
	if (!g_pipeline && !g_mod) return;
	const ULONGLONG last = g_lastUsedTick.load(std::memory_order_relaxed);
	const ULONGLONG now = GetTickCount64();
	if (last != 0 && now >= last && (now - last) < kIdleReleaseMs) {
		scheduleIdleCheck();
		return;
	}
	releaseLocked();
	SetProcessWorkingSetSize(GetCurrentProcess(), static_cast<SIZE_T>(-1), static_cast<SIZE_T>(-1));
}
