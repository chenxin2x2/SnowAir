#include "pch.h"
#include "../include/Label.h"
#include "../include/WinBase.h"
#include "../include/Text.h"
#include "../include/Util.h"

namespace Ling {

    Label::Label(WinBase* win) : Node(win)
    {
        // 默认让 Text 在容器内居中；使用者可通过 Node::setJustify/setAlign 覆盖。
        text = makeChild<Text>();
    }

    Label::~Label()
    {
        if (hooksInstalled && win) {
            win->onMouseDown.remove(downTok);
            win->onMouseMove.remove(moveTok);
            win->onMouseUp.remove(upTok);
            win->onKeyDown.remove(keyTok);
            win->onCursor.remove(cursorTok);
        }
    }

    std::wstring Label::getText()
    {
        return text->getText();
    }

    void Label::setText(const std::wstring& s)       { text->setText(s); }
    void Label::setFontSize(float v)                 { text->setFontSize(v); }
    void Label::setFontFamily(const std::wstring& f) { text->setFontFamily(f); }
    void Label::setFontWeight(int weight)            { text->setFontWeight(weight); }
    void Label::setColor(Color c)                    { text->setColor(c); }

    void Label::setSelectable(bool val)
    {
        selectable = val;
        if (val) ensureHooks();
        if (!val) {
            selAnchor = selCaret = 0;
            text->setSelectionRange(0, 0);
        }
    }

    void Label::setHandCursor(bool val)
    {
        handCursor = val;
        if (val) ensureHooks();
    }

    void Label::setTextRangeColor(int start, int end, Color color)
    {
        text->setTextRangeColor(start, end, color);
    }

    void Label::ensureHooks()
    {
        if (hooksInstalled || !win) return;
        hooksInstalled = true;
        auto weakThis = getWeakThis();
        downTok   = win->onMouseDown.add([this, weakThis](POINT pos, bool isRight) { if (!weakThis.lock()) return; onDown(pos, isRight); });
        moveTok   = win->onMouseMove.add([this, weakThis](POINT pos)               { if (!weakThis.lock()) return; onMove(pos); });
        upTok     = win->onMouseUp  .add([this, weakThis](POINT pos, bool isRight) { if (!weakThis.lock()) return; onUp(pos, isRight); });
        keyTok    = win->onKeyDown  .add([this, weakThis](UINT key)                { if (!weakThis.lock()) return; onKey(key); });
        cursorTok = win->onCursor   .add([this, weakThis](bool* handled)           { if (!weakThis.lock()) return; onCursorEvent(handled); });
    }

    void Label::onDown(POINT pos, bool isRight)
    {
        if (isRight || !isVisible()) return;
        if (!isPosIn(pos)) {
            if (selAnchor != selCaret) {
                selAnchor = selCaret = 0;
                text->setSelectionRange(0, 0);
            }
            return;
        }
        downPos = pos;
        if (selectable || handCursor) {
            const int idx = text->hitTextIndex(pos);
            selAnchor = selCaret = idx;
            text->setSelectionRange(0, 0);
            if (selectable) {
                dragging = true;
                SetCapture(win->hwnd);
            }
        }
    }

    void Label::onMove(POINT pos)
    {
        if (dragging) {
            selCaret = text->hitTextIndex(pos);
            text->setSelectionRange(selAnchor, selCaret);
            return;
        }
        if (!isVisible()) {
            isHover = false;
            return;
        }
        isHover = isPosIn(pos);
    }

    void Label::onUp(POINT pos, bool isRight)
    {
        if (isRight) return;
        const bool wasDragging = dragging;
        if (dragging) {
            dragging = false;
            ReleaseCapture();
        }
        if (!isVisible()) return;
        if (isPosIn(pos)) {
            const int dx = std::abs(pos.x - downPos.x);
            const int dy = std::abs(pos.y - downPos.y);
            if ((!wasDragging || selAnchor == selCaret) && dx <= 4 && dy <= 4) {
                onTextClick(this, text->hitTextIndex(pos));
            }
        }
    }

    void Label::onKey(UINT key)
    {
        if (!selectable || selAnchor == selCaret) return;
        const bool isCtrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
        if (isCtrl && key == 'C') {
            const auto s = text->getText();
            const int a = std::clamp(std::min(selAnchor, selCaret), 0, (int)s.size());
            const int b = std::clamp(std::max(selAnchor, selCaret), a, (int)s.size());
            if (b > a) Util::setTextToClipboard(s.substr(a, b - a));
        }
    }

    void Label::onCursorEvent(bool* handled)
    {
        if (!isVisible() || !isHover) return;
        if (handCursor) {
            SetCursor(LoadCursor(nullptr, IDC_HAND));
            *handled = true;
        }
        else if (selectable) {
            SetCursor(LoadCursor(nullptr, IDC_IBEAM));
            *handled = true;
        }
    }
}
