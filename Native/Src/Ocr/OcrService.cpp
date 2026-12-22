#include "pch.h"
#include "OcrService.h"
#include "SystemOcr.h"
#include "LwPpOcrEngine.h"
#include "OneOcrEngine.h"
#include "../Setting.h"
#include "../RunLog.h"

#include <vector>
#include <new>
#include <exception>

OcrService& OcrService::instance()
{
	static OcrService inst;
	return inst;
}

std::wstring OcrService::engineDisplayName(OcrEngineKind kind)
{
	switch (kind) {
	case OcrEngineKind::PpOcrV6: return L"PP-OCRv6";
	case OcrEngineKind::OneOcr: return L"OneOCR (Win11)";
	case OcrEngineKind::System: return L"系统 OCR";
	}
	return L"OCR";
}

namespace {
	// 设置里存的是「偏好」，实际跑哪个引擎由可用性决定：
	//   · OneOCR 自动探测 Win11 截图工具自带文件，可用即进候选（零体积、极快）；
	//   · PP-OCRv6 要另下组件（运行时 + 模型），不可用就不进候选；
	//   · 系统 OCR 是 Windows 自带的，始终进候选。
	std::vector<OcrEngineKind> engineOrder(OcrEngineKind prefer, bool oneOcrReady, bool ppOcrReady)
	{
		std::vector<OcrEngineKind> order;
		auto push = [&](OcrEngineKind k) {
			for (auto cur : order) if (cur == k) return;
			order.push_back(k);
		};
		if (prefer == OcrEngineKind::OneOcr) {
			if (oneOcrReady) push(OcrEngineKind::OneOcr);
			if (ppOcrReady) push(OcrEngineKind::PpOcrV6);
			push(OcrEngineKind::System);
		}
		else if (prefer == OcrEngineKind::System) {
			push(OcrEngineKind::System);
			if (oneOcrReady) push(OcrEngineKind::OneOcr);
			if (ppOcrReady) push(OcrEngineKind::PpOcrV6);
		}
		else {
			if (ppOcrReady) push(OcrEngineKind::PpOcrV6);
			if (oneOcrReady) push(OcrEngineKind::OneOcr);
			push(OcrEngineKind::System);
		}
		return order;
	}

	// 原生引擎的 SEH 隔离放在引擎内部（LwPpOcrEngine::callNativeRun / OneOcrEngine::callNativeRun）：
	// SEH 不会展开中间帧，放在这一层会让引擎的互斥量析构不到、永久卡住。这里只管
	// C++ 侧的异常（内存不足等），见下面 recognize 里的 try/catch。
	OcrResult runEngine(OcrEngineKind kind, int w, int h, const BYTE* bgra)
	{
		if (kind == OcrEngineKind::OneOcr) return OneOcrEngine::recognize(w, h, bgra);
		if (kind == OcrEngineKind::PpOcrV6) return LwPpOcrEngine::recognize(w, h, bgra);
		return SystemOcr::recognize(w, h, bgra);
	}
}

// 候选顺序由「偏好 + 可用性」决定（见 engineOrder），按顺序跑：
//   · 成功就用它的结果；
//   · 引擎跑通了但没认出字 —— 这是结论，不换引擎（换过去只会拿另一台的误检/空白当答案，
//     同一张图的结果反而时好时坏）；
//   · 引擎自己起不来（文件损坏 / 初始化失败，见 OcrResult::engineUnavailable）才换下一个。
// 全都失败时报**首选**引擎的原因：那才是用户真正需要知道的那条。
//
// 旧配置里残留的 1/2/3（v5 / v4 / Tesseract，均已下架）和 5（云识别，Lite 版已移除）
// 以及任何非法值都落进 else 分支，按 PP-OCRv6 偏好处理。
OcrResult OcrService::recognize(int w, int h, const BYTE* bgra)
{
	const ULONGLONG t0 = GetTickCount64();
	const auto prefer = static_cast<OcrEngineKind>(Setting::get()->getOcrEngine());
	const std::vector<OcrEngineKind> order = engineOrder(prefer,
		OneOcrEngine::isAvailable(), LwPpOcrEngine::isInstalled());

	OcrResult firstFailure;
	for (size_t i = 0; i < order.size(); ++i) {
		const ULONGLONG e0 = GetTickCount64();
		OcrResult got;
		try {
			got = runEngine(order[i], w, h, bgra);
		}
		catch (const std::bad_alloc&) {
			got.error = L"OCR 内存不足";
			got.engineUnavailable = true;
		}
		catch (const std::exception&) {
			got.error = L"OCR 引擎运行异常";
			got.engineUnavailable = true;
		}
		catch (...) {
			got.error = L"OCR 引擎运行异常";
			got.engineUnavailable = true;
		}
		const ULONGLONG eCost = GetTickCount64() - e0;
		if (got.ok) {
			got.fellBack = (i > 0);   // 不是首选引擎给的结果
			RunLog::info(L"ocr: size=" + std::to_wstring(w) + L"x" + std::to_wstring(h)
				+ L" used=" + engineDisplayName(got.engineUsed)
				+ L" fallback=" + std::to_wstring(got.fellBack ? 1 : 0)
				+ L" regions=" + std::to_wstring(got.regions.size())
				+ L" cost=" + std::to_wstring(eCost) + L"ms total=" + std::to_wstring(GetTickCount64() - t0) + L"ms");
			return got;
		}
		RunLog::warn(L"ocr: engine=" + engineDisplayName(order[i])
			+ L" unavailable=" + std::to_wstring(got.engineUnavailable ? 1 : 0)
			+ L" cost=" + std::to_wstring(eCost) + L"ms err=" + got.error);
		if (!got.engineUnavailable) return got;
		if (i == 0) firstFailure = got;
	}
	return firstFailure;
}
