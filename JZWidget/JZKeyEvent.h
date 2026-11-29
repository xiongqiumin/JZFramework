#ifndef JZ_KEY_EVENT_H_
#define JZ_KEY_EVENT_H_
#include <inttypes.h>
#include <string>
#include "JZEvent.h"

// 键盘事件。
//   key:       框架统一键码 (JZKey), 由消息层从平台虚拟键码映射填入。
//   modifiers: Shift/Ctrl/Alt 组合 (文本控件据此区分 移动光标 / 扩展选区)
//   text:      该按键产生的可打印文本 (UTF-8); 功能键为空。
//              IME 上屏的内容不走这里, 而是走 JZImeEvent::ResultStr。

// 框架统一键码: 数值与 Win32 VK_* 完全一致 (消息层直接透传 wParam), 但枚举名
// 统一加 Key_ 前缀, 避免与 <windows.h> 的 VK_* 宏冲突, 也不必包含该头文件。
// 业务代码一律写 JZKey::Key_Left / JZKey::Key_A, 不再各自定义 VK_*_ 常量。
enum JZKey : uint32_t {
    // ---- 控制 / 导航 (0x08 - 0x2E) ----
    Key_Backspace = 0x08,   // VK_BACK
    Key_Tab       = 0x09,   // VK_TAB
    Key_Return    = 0x0D,   // VK_RETURN (Enter)
    Key_Shift     = 0x10,   // VK_SHIFT (通用; 左右见 Key_LShift / Key_RShift)
    Key_Control   = 0x11,   // VK_CONTROL
    Key_Alt       = 0x12,   // VK_MENU
    Key_Pause     = 0x13,   // VK_PAUSE
    Key_CapsLock  = 0x14,   // VK_CAPITAL
    Key_Escape    = 0x1B,   // VK_ESCAPE
    Key_Space     = 0x20,   // VK_SPACE
    Key_PageUp    = 0x21,   // VK_PRIOR
    Key_PageDown  = 0x22,   // VK_NEXT
    Key_End       = 0x23,   // VK_END
    Key_Home      = 0x24,   // VK_HOME
    Key_Left      = 0x25,   // VK_LEFT
    Key_Up        = 0x26,   // VK_UP
    Key_Right     = 0x27,   // VK_RIGHT
    Key_Down      = 0x28,   // VK_DOWN
    Key_Insert    = 0x2D,   // VK_INSERT
    Key_Delete    = 0x2E,   // VK_DELETE

    // ---- 字母 / 数字: 与 ASCII 大写码一致 (0x30 - 0x5A) ----
    Key_0 = 0x30, Key_1 = 0x31, Key_2 = 0x32, Key_3 = 0x33, Key_4 = 0x34,
    Key_5 = 0x35, Key_6 = 0x36, Key_7 = 0x37, Key_8 = 0x38, Key_9 = 0x39,
    Key_A = 0x41, Key_B = 0x42, Key_C = 0x43, Key_D = 0x44, Key_E = 0x45,
    Key_F = 0x46, Key_G = 0x47, Key_H = 0x48, Key_I = 0x49, Key_J = 0x4A,
    Key_K = 0x4B, Key_L = 0x4C, Key_M = 0x4D, Key_N = 0x4E, Key_O = 0x4F,
    Key_P = 0x50, Key_Q = 0x51, Key_R = 0x52, Key_S = 0x53, Key_T = 0x54,
    Key_U = 0x55, Key_V = 0x56, Key_W = 0x57, Key_X = 0x58, Key_Y = 0x59,
    Key_Z = 0x5A,

    // ---- Win / 小键盘 (0x5B - 0x6F) ----
    Key_LWin     = 0x5B,    // VK_LWIN
    Key_RWin     = 0x5C,    // VK_RWIN
    Key_Apps     = 0x5D,    // VK_APPS (菜单键)
    Key_Sleep    = 0x5F,    // VK_SLEEP
    Key_Numpad0  = 0x60, Key_Numpad1 = 0x61, Key_Numpad2 = 0x62,
    Key_Numpad3  = 0x63, Key_Numpad4 = 0x64, Key_Numpad5 = 0x65,
    Key_Numpad6  = 0x66, Key_Numpad7 = 0x67, Key_Numpad8 = 0x68,
    Key_Numpad9  = 0x69,
    Key_Multiply = 0x6A,    // VK_MULTIPLY (小键盘 *)
    Key_Add      = 0x6B,    // VK_ADD (小键盘 +)
    Key_Separator = 0x6C,   // VK_SEPARATOR
    Key_Subtract = 0x6D,    // VK_SUBTRACT (小键盘 -)
    Key_Decimal  = 0x6E,    // VK_DECIMAL (小键盘 .)
    Key_Divide   = 0x6F,    // VK_DIVIDE (小键盘 /)

    // ---- 功能键 (0x70 - 0x87) ----
    Key_F1  = 0x70, Key_F2  = 0x71, Key_F3  = 0x72, Key_F4  = 0x73,
    Key_F5  = 0x74, Key_F6  = 0x75, Key_F7  = 0x76, Key_F8  = 0x77,
    Key_F9  = 0x78, Key_F10 = 0x79, Key_F11 = 0x7A, Key_F12 = 0x7B,
    Key_F13 = 0x7C, Key_F14 = 0x7D, Key_F15 = 0x7E, Key_F16 = 0x7F,
    Key_F17 = 0x80, Key_F18 = 0x81, Key_F19 = 0x82, Key_F20 = 0x83,
    Key_F21 = 0x84, Key_F22 = 0x85, Key_F23 = 0x86, Key_F24 = 0x87,

    // ---- 锁定 / 左右修饰键 (0x90 - 0xA5) ----
    Key_NumLock   = 0x90,   // VK_NUMLOCK
    Key_ScrollLock = 0x91,  // VK_SCROLL
    Key_LShift    = 0xA0,   // VK_LSHIFT
    Key_RShift    = 0xA1,   // VK_RSHIFT
    Key_LControl  = 0xA2,   // VK_LCONTROL
    Key_RControl  = 0xA3,   // VK_RCONTROL
    Key_LAlt      = 0xA4,   // VK_LMENU
    Key_RAlt      = 0xA5,   // VK_RMENU

    // ---- OEM 符号键 (0xBA - 0xE2; 名字跟 VK_OEM_* 一致) ----
    Key_Oem1      = 0xBA,   // ';' ':'
    Key_OemPlus   = 0xBB,   // '=' '+'
    Key_OemComma  = 0xBC,   // ',' '<'
    Key_OemMinus  = 0xBD,   // '-' '_'
    Key_OemPeriod = 0xBE,   // '.' '>'
    Key_Oem2      = 0xBF,   // '/' '?'
    Key_Oem3      = 0xC0,   // '`' '~'
    Key_Oem4      = 0xDB,   // '[' '{'
    Key_Oem5      = 0xDC,   // '\' '|'
    Key_Oem6      = 0xDD,   // ']' '}'
    Key_Oem7      = 0xDE,   // '\'' '"'
    Key_Oem8      = 0xDF,
    Key_Oem102    = 0xE2,   // '<' '>' (非美式键盘)
};

class JZFRAMEWORK_API JZKeyEvent : public JZEvent
{
public:
    enum Modifier {
        NoModifier    = 0x00,
        ShiftModifier = 0x01,
        CtrlModifier  = 0x02,
        AltModifier   = 0x04,
    };

    explicit JZKeyEvent(uint32_t key = 0, uint32_t modifiers = NoModifier,
                        const std::string& text = std::string(), bool repeat = false);

    uint32_t key() const;
    uint32_t modifiers() const;
    const std::string& text() const;

    // 长按产生的重复键 (由消息层根据 lParam 的 bit30 填入)
    bool isRepeat() const;

    // 按下 / 释放 (消息层对 WM_KEYUP 置 false)
    bool isPress() const;
    void setPress(bool press);

    bool shift() const { return (m_modifiers & ShiftModifier) != 0; }
    bool ctrl()  const { return (m_modifiers & CtrlModifier)  != 0; }
    bool alt()   const { return (m_modifiers & AltModifier)   != 0; }

private:
    uint32_t    m_key = 0;
    uint32_t    m_modifiers = NoModifier;
    std::string m_text;
    bool        m_repeat = false;
    bool        m_press = true;
};

#endif // JZ_KEY_EVENT_H_
