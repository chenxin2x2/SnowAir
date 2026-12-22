#pragma once
#include "OcrTypes.h"
#include <windows.h>
#include <string>

// Windows 11 截图工具内置的高速离线深度学习 OCR（oneocr.dll + oneocr.onemodel）。
// 零额外体积：运行时自动探测本机 WindowsApps 下的 Microsoft.ScreenSketch / Photos 安装目录，
// 也可识别放在 %AppData%\SnowAir\plugin\oneocr\ 下的手动文件。
// 与 LwPpOcrEngine 一致：内部带 SEH 崩溃隔离，并支持空闲延迟释放（避免每次截图重复冷加载）。
namespace OneOcrEngine {
	// 本机是否检测到可用的 oneocr.dll + oneocr.onemodel（结果会缓存，极快）
	bool isAvailable();
	// 当前命中的 oneocr 目录路径（便于诊断/日志；未找到返回空串）
	std::wstring detectedDir();
	// 对 BGRA（top-down、行紧凑、步长 = w*4）图像执行识别
	OcrResult recognize(int w, int h, const BYTE* bgra);
	// 立即释放引擎与 DLL（进程退出 / 显式卸载时用）
	void release();
	// 空闲延迟释放：距上次使用不足 3 分钟时延后回收，保持热启动；超时后再释放回内存
	void releaseIfIdle();
}
