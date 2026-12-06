#pragma once
#include <cstdint>
#include <string>
#include <vector>
#include "app/app.h"

// Modern Invert Camera Y option (persisted in settings.toml)
// default: false (Modern standard: Stick UP = Look UP, Stick DOWN = Look DOWN)
// true: Classic 2005 Xbox inverted (Stick UP = Look DOWN, Stick DOWN = Look UP)
extern bool s_invert_y;

// Native Audio/Video pages and secondary graphics debug overlay
void GraphicsMenu_Init();
void GraphicsMenu_RenderUi(double fps);
void GraphicsMenu_ProcessPad(int port, input::Pad& pad, input::ControllerCancel cancel);
bool GraphicsMenu_IsOpen();
void GraphicsMenu_SetOpen(bool open);
bool GraphicsMenu_GetInvertY();
void GraphicsMenu_SetInvertY(bool invert);
// Runtime pages reuse the four original Audio/Video widgets and text nodes.
// role0..3 are labels, role4 the title, role5 the original A-button hint.
bool GraphicsMenu_NativeText(int role, bool value, std::string& text);
int GraphicsMenu_TakeNativeSelection();

enum class MenuSound : int {
    Confirm = 0,
    Back = 1,
    Invalid = 2,
    Toggle = 3,
    Adjust = 4,
    Up = 5,
    Right = 6,
    Left = 7,
    Down = 8,
};
std::vector<int> GraphicsMenu_TakePendingSounds();

// Native Controls submenu text handler (replaces labels, values, titles and hints)
bool ControlsMenu_NativeText(int role, bool is_value, std::string& text);

// Native Keyboard & Mouse and PC Port Settings submenu text handlers
bool KeyboardMouseMenu_NativeText(int role, bool is_value, std::string& text);
bool PcPortMenu_NativeText(int role, bool is_value, std::string& text);

// Native Options menu highlight row offset (accounts for Keyboard & Mouse and PC Port Settings)
int OptionsMenu_HighlightOffset();
int OptionsMenu_SelectedRow();
bool GraphicsMenu_TakeResumeRequest();

uint32_t GraphicsMenu_KeyboardDescriptor();
void GraphicsMenu_SetKeyboardDescriptor(uint32_t desc);
int GraphicsMenu_TakeKeyboardTransition();

uint32_t GraphicsMenu_PcPortDescriptor();
void GraphicsMenu_SetPcPortDescriptor(uint32_t desc);
int GraphicsMenu_TakePcPortTransition();

bool MainMenu_ExitSelected();

// Scoped layout for the expanded display and input reference lists.
struct GraphicsMenuRows {
    int count = 0;
    int selected = 0;
    float top_margin_rows = 0.0f; // Shift from the first native row, measured in native row strides.
    float row_scale = 1.0f;       // Row spacing multiplier relative to the native row stride.
};
GraphicsMenuRows GraphicsMenu_CompactRows();
std::string GraphicsMenu_CompactRowText(int row, bool value);
