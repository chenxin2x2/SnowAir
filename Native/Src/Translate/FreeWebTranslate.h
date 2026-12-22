#pragma once
#include "TranslateTypes.h"

namespace FreeWebTranslate {
	void translate(const TranslateRequest& req, TranslateCallback cb);
	// 把用户填写的 Base URL 或完整地址统一规范为 Chat Completions 端点（供自定义模型与自检共用）
	std::wstring normalizeCustomEndpoint(const std::wstring& rawUrl);
}
