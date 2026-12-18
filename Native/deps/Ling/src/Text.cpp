#include "pch.h"
#include "../include/Text.h"
#include "../include/WinBase.h"
#include "../include/ScrollerBox.h"
#include "../include/D2D.h"

namespace Ling {

    Text::Text(WinBase* win) : Node(win)
    {
        YGNodeSetContext(this->node, this);
        YGNodeSetMeasureFunc(this->node, &Text::measureCB);
    }

    Text::~Text()
    {
    }

    // 契约：measureFunc 必须是纯函数 —— 只读当前节点的度量信息并返回尺寸，
    // 不得修改 style、不得创建/销毁 Composition 资源。否则会在同一次
    // CalculateLayout 内触发 yoga 的重测量循环上限，导致后续兄弟节点的布局
    // 输出为“未完成的中间状态”，视觉上表现为最后一条节点被截掉一半。
    YGSize Text::measureCB(YGNodeConstRef node, float, YGMeasureMode, float, YGMeasureMode)
    {
        auto self = static_cast<Text*>(YGNodeGetContext(node));
        if (!self->textLayout) return { 0.f, 0.f };
        DWRITE_TEXT_METRICS m;
        self->textLayout->GetMetrics(&m);
        // 向上取整到整像素，返回给 yoga 用于布局（下游会得到整数 x/y）。
        return { std::ceil(m.width), std::ceil(m.height) };
    }

    void Text::makeLayout()
    {
        auto d2d = D2D::get();
        if (!d2d || !d2d->dwriteFactory) return;
        auto format = d2d->getTextFormat(fontFamily);
        d2d->dwriteFactory->CreateTextLayout(text.data(), (UINT32)text.length(), format, FLT_MAX, FLT_MAX, textLayout.ReleaseAndGetAddressOf());
        if (!textLayout) return;
        textLayout->SetFontSize(fontSize * win->dpi, { 0, INT_MAX });
        textLayout->SetFontWeight(fontWeight, { 0, INT_MAX });
        if (!fontFamily.empty()) {
            // format 已经是对应集合的了，这句是为了在同一集合内指定具体族名
            // （比如系统集合里从默认的雅黑换成别的）
            textLayout->SetFontFamilyName(fontFamily.data(), { 0, INT_MAX });
        }
    }

    void Text::setText(const std::wstring& text)
    {
        this->text = text;
        rangeColors.clear();
        selStart_ = 0;
        selEnd_ = 0;
        makeLayout();
        YGNodeMarkDirty(node);
        win->refresh();
    }

    std::wstring Text::getText()
    {
        return text;
    }

    void Text::setFontSize(float val)
    {
        this->fontSize = val;
        if (textLayout.Get()) {
            textLayout->SetFontSize(fontSize * win->dpi, { 0, INT_MAX });
        }
        YGNodeMarkDirty(node);
        if (surface) paint();
    }

    void Text::setFontFamily(const std::wstring& val)
    {
        this->fontFamily = val;
        // 换族名可能意味着换字体集合（图标字体自成一个集合），只改 layout 上的族名不够，
        // 那样在系统集合里找不到图标字体，会退回默认字体显示成方块
        if (textLayout.Get()) makeLayout();
        YGNodeMarkDirty(node);
        if (surface) paint();
    }

    void Text::setFontWeight(int weight)
    {
        const auto wVal = static_cast<DWRITE_FONT_WEIGHT>(std::clamp(weight, 100, 999));
        if (fontWeight == wVal) return;
        fontWeight = wVal;
        if (textLayout.Get()) {
            textLayout->SetFontWeight(fontWeight, { 0, INT_MAX });
        }
        YGNodeMarkDirty(node);
        if (surface) paint();
    }

    void Text::setColor(Color color)
    {
        if (this->color == color) return;
        this->color = color;
        if (surface) paint();
    }

    void Text::setTextRangeColor(int start, int end, Color rangeColor)
    {
        if (end <= start) {
            if (rangeColors.empty()) return;
            rangeColors.clear();
            if (surface) paint();
            return;
        }
        start = std::clamp(start, 0, (int)text.size());
        end = std::clamp(end, start, (int)text.size());
        if (end <= start) return;
        bool updated = false;
        for (auto& r : rangeColors) {
            if (r.start == start && r.end == end) {
                r.color = rangeColor;
                updated = true;
                break;
            }
        }
        if (!updated) {
            rangeColors.push_back({ start, end, rangeColor });
        }
        if (surface) paint();
    }

    void Text::setSelectionRange(int start, int end)
    {
        const int a = std::clamp(std::min(start, end), 0, (int)text.size());
        const int b = std::clamp(std::max(start, end), 0, (int)text.size());
        if (selStart_ == a && selEnd_ == b) return;
        selStart_ = a;
        selEnd_ = b;
        if (surface) paint();
    }

    int Text::hitTextIndex(POINT winPos) const
    {
        if (!textLayout) return 0;
        float scrollY = 0.f;
        const Node* child = this;
        for (const Node* p = parent; p; child = p, p = p->parent) {
            if ((p->typeMask() & ScrollerBox::kTag) != 0) {
                auto* sb = static_cast<const ScrollerBox*>(p);
                if (child == sb->content) scrollY += sb->getScrollY();
            }
        }
        const float lx = static_cast<float>(winPos.x) - x;
        const float ly = static_cast<float>(winPos.y) + scrollY - y;
        BOOL isTrailingHit{ FALSE }, isInside{ FALSE };
        DWRITE_HIT_TEST_METRICS hm{};
        textLayout->HitTestPoint(lx, ly, &isTrailingHit, &isInside, &hm);
        int idx = static_cast<int>(hm.textPosition);
        if (isTrailingHit) idx += static_cast<int>(hm.length);
        return std::clamp(idx, 0, static_cast<int>(text.size()));
    }

    void Text::onDpiChanged()
    {
        if (textLayout.Get()) {
            textLayout->SetFontSize(fontSize * win->dpi, { 0, INT_MAX });
            YGNodeMarkDirty(node);
        }
    }

    void Text::layout()
    {
        Node::layout();
        paint();
    }

    void Text::paint()
    {
        // 此时 w/h 已经是 measureCB 返回的整数像素，一次到位创建/resize。
        const int pxW = static_cast<int>(w);
        const int pxH = static_cast<int>(h);
        if (pxW <= 0 || pxH <= 0 || !textLayout) return;
        if (!surface) {
            auto d2d = D2D::get();
            surface = d2d->createDrawingSurface(win->compositor, (float)pxW, (float)pxH);
            auto brush = win->compositor.CreateSurfaceBrush(surface);
            visual.Brush(brush);
        }
        else {
            auto sz = surface.SizeInt32();
            if (sz.Width != pxW || sz.Height != pxH) {
                surface.Resize({ pxW, pxH });
            }
        }

        auto s = surface.as<ABI::Windows::UI::Composition::ICompositionDrawingSurfaceInterop>();
        ComPtr<ID2D1DeviceContext> ctx;
        POINT offset{};
        s->BeginDraw(nullptr, __uuidof(ID2D1DeviceContext), reinterpret_cast<void**>(ctx.GetAddressOf()), &offset);
        auto trans = D2D1::Matrix3x2F::Translation((float)offset.x, (float)offset.y);
        ctx->SetTransform(trans);
        ctx->Clear(0);    // surface 只画字，背景由外层容器负责

        if (selEnd_ > selStart_) {
            ComPtr<ID2D1SolidColorBrush> selBrush;
            ctx->CreateSolidColorBrush(Color(0x99C9EF99).getD2DColor(), selBrush.GetAddressOf());
            UINT32 count{ 0 };
            textLayout->HitTestTextRange((UINT32)selStart_, (UINT32)(selEnd_ - selStart_), 0.f, 0.f, nullptr, 0, &count);
            if (count > 0) {
                std::vector<DWRITE_HIT_TEST_METRICS> metrics(count);
                if (SUCCEEDED(textLayout->HitTestTextRange((UINT32)selStart_, (UINT32)(selEnd_ - selStart_), 0.f, 0.f,
                    metrics.data(), count, &count))) {
                    for (const auto& m : metrics) {
                        ctx->FillRectangle(D2D1::RectF(m.left, m.top, m.left + m.width, m.top + m.height), selBrush.Get());
                    }
                }
            }
        }

        ComPtr<ID2D1SolidColorBrush> brush;
        ctx->CreateSolidColorBrush(color.getD2DColor(), brush.GetAddressOf());

        std::vector<ComPtr<ID2D1SolidColorBrush>> rangeBrushes;
        textLayout->SetDrawingEffect(nullptr, { 0, (UINT32)text.size() });
        if (!rangeColors.empty()) {
            rangeBrushes.reserve(rangeColors.size());
            for (const auto& rc : rangeColors) {
                if (rc.end > rc.start && rc.start < (int)text.size()) {
                    const UINT32 len = (UINT32)(std::min(rc.end, (int)text.size()) - rc.start);
                    ComPtr<ID2D1SolidColorBrush> rb;
                    ctx->CreateSolidColorBrush(rc.color.getD2DColor(), rb.GetAddressOf());
                    textLayout->SetDrawingEffect(rb.Get(), { (UINT32)rc.start, len });
                    rangeBrushes.push_back(std::move(rb));
                }
            }
        }

        // metric = surface 尺寸，从 (0,0) 起画即可
        ctx->DrawTextLayout({ 0.f, 0.f }, textLayout.Get(), brush.Get(), D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
        if (!rangeBrushes.empty()) {
            textLayout->SetDrawingEffect(nullptr, { 0, (UINT32)text.size() });
        }
        s->EndDraw();
    }
}
