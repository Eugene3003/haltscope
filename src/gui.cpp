/*
 * The window of "haltscope -g", made of plain Windows controls. The debugger
 * runs on a thread of its own (view.c): at every stop it sends a View of the
 * program, then waits here for the next command.
 */
#include <windows.h>
#include <commctrl.h>
#include <commdlg.h>
#include <process.h>

#include <cstdio>
#include <cstring>
#include <deque>
#include <string>
#include <vector>

#include "gui.h"

namespace {

enum {
    ID_CONTINUE = 100, ID_PAUSE, ID_NEXT, ID_STEP, ID_FINISH,
    ID_NEXT_INSTRUCTION, ID_STEP_INSTRUCTION, ID_STOP, ID_TOGGLE, ID_RESTART,
    ID_SOURCE = 200, ID_CODE, ID_REGISTERS, ID_TABS, ID_STACK, ID_THREADS,
    ID_BREAKPOINTS, ID_MEMORY, ID_MEMORY_WHERE, ID_LOG, ID_COMMAND, ID_STATUS,
    ID_VARIABLES
};

const UINT MESSAGE_OUTPUT = WM_APP + 1, MESSAGE_VIEW = WM_APP + 2,
           MESSAGE_RUNNING = WM_APP + 3, MESSAGE_ENDED = WM_APP + 4;
const UINT_PTR TIMER_SLOW = 1, TIMER_RETRY = 2;
const UINT SLOW_MS = 150, RETRY_MS = 100;
const ULONGLONG CLOSE_MS = 5000;        /* then leave a stuck program behind */
const size_t LOG_LIMIT = 200000;

struct Button { int id; const char *text; const char *command; int width; };
const Button BUTTONS[] = {
    { ID_CONTINUE,         "Continue  F5",          "c",        90 },
    { ID_PAUSE,            "Pause  F6",             nullptr,    80 },
    { ID_NEXT,             "Step over  F10",        "n",       100 },
    { ID_STEP,             "Step into  F11",        "s",       100 },
    { ID_FINISH,           "Step out  Shift+F11",   "finish",  130 },
    { ID_NEXT_INSTRUCTION, "Over instr.  F8",       "ni",      100 },
    { ID_STEP_INSTRUCTION, "Into instr.  F7",       "si",      100 },
    { ID_RESTART,          "Restart  Ctrl+Shift+F5", "restart", 135 },
    { ID_STOP,             "Stop  Shift+F5",        "q",        95 },
};
const int BUTTON_COUNT = sizeof BUTTONS / sizeof BUTTONS[0];
const char *const TAB_NAMES[] = { "Call stack", "Variables", "Threads", "Breakpoints",
                                  "Memory" };
const int TAB_COUNT = sizeof TAB_NAMES / sizeof TAB_NAMES[0];

HWND main_window, buttons[BUTTON_COUNT], source_list, code_list, register_list;
HWND tabs, stack_list, variable_list, thread_list, breakpoint_list, memory_where;
HWND memory_list;
HWND log_box, command_box, status_bar;
HFONT mono_font, ui_font;
int dpi = 96;
WNDPROC edit_procedure;

View *view;                             /* the latest, or null */
std::string source_file;                /* the one the source list shows */
std::vector<std::string> source_lines;
int source_width;                       /* of the longest line, in pixels */

bool stopped;                           /* the debugger waits for a command */
bool ran_since_view;                    /* the program has run since the last */
bool running_shown;                     /* it has run long enough to say so */
bool ended, closing;
bool attached;                          /* to a program we did not start */
const char *when_stopped;               /* a command to give once it has stopped */
ULONGLONG close_started;

std::vector<std::string> history;
size_t history_at;

/* shared with the debugger's thread */
CRITICAL_SECTION lock;
CONDITION_VARIABLE command_ready = CONDITION_VARIABLE_INIT;
std::deque<std::string> commands;
std::string output;
bool output_posted, no_more_commands;

int scaled(int pixels)
{
    return MulDiv(pixels, dpi, 96);
}

/* ---- the lists -------------------------------------------------------- */

void add_column(HWND list, int index, const char *title, int width)
{
    LVCOLUMNA column = {};
    column.mask = LVCF_TEXT | LVCF_WIDTH;
    column.pszText = const_cast<char *>(title);
    column.cx = scaled(width);
    SendMessageA(list, LVM_INSERTCOLUMNA, (WPARAM)index, (LPARAM)&column);
}

HWND make_child(const char *class_name, const char *text, DWORD style, int id,
                HFONT font, DWORD extended = 0)
{
    HWND child = CreateWindowExA(extended, class_name, text, WS_CHILD | style,
                                 0, 0, 0, 0, main_window, (HMENU)(INT_PTR)id,
                                 GetModuleHandleA(nullptr), nullptr);
    SendMessageA(child, WM_SETFONT, (WPARAM)font, FALSE);
    return child;
}

HWND make_list(int id, DWORD more_styles = 0)
{
    HWND list = make_child(WC_LISTVIEWA, "",
                           LVS_REPORT | LVS_SINGLESEL | LVS_SHOWSELALWAYS |
                           LVS_NOSORTHEADER | WS_TABSTOP | WS_CLIPSIBLINGS | more_styles,
                           id, mono_font, WS_EX_CLIENTEDGE);
    ListView_SetExtendedListViewStyle(list, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);
    ShowWindow(list, SW_SHOW);
    return list;
}

int selected_item(HWND list)
{
    return ListView_GetNextItem(list, -1, LVNI_SELECTED);
}

/* The last column takes what is left, or more if its text needs more. */
void fit_last_column(HWND list, int last, int needed)
{
    RECT outer;
    GetWindowRect(list, &outer);
    int room = outer.right - outer.left - 2 * GetSystemMetrics(SM_CXEDGE) -
               GetSystemMetrics(SM_CXVSCROLL);
    for (int i = 0; i < last; i++)
        room -= ListView_GetColumnWidth(list, i);
    ListView_SetColumnWidth(list, last, room > needed ? room : needed);
}

/* The registers are shown side by side: half of them in each pair of columns. */
void fill_registers(const Table &table)
{
    int half = (table.count + 1) / 2;

    SendMessageA(register_list, WM_SETREDRAW, FALSE, 0);
    ListView_DeleteAllItems(register_list);
    for (int i = 0; i < table.count; i++) {
        LVITEMA item = {};
        item.mask = LVIF_TEXT;
        item.iItem = i % half;
        item.iSubItem = i < half ? 0 : 2;
        item.pszText = table.rows[i].cells[0];
        SendMessageA(register_list, i < half ? LVM_INSERTITEMA : LVM_SETITEMTEXTA,
                     (WPARAM)(i < half ? 0 : item.iItem), (LPARAM)&item);
        item.iSubItem++;
        item.pszText = table.rows[i].cells[1];
        SendMessageA(register_list, LVM_SETITEMTEXTA, (WPARAM)item.iItem, (LPARAM)&item);
    }
    SendMessageA(register_list, WM_SETREDRAW, TRUE, 0);
    InvalidateRect(register_list, nullptr, TRUE);
}

/* The register under a row and column of the list, or -1. */
int register_at(int row, int column)
{
    int half = view ? (view->registers.count + 1) / 2 : 0;
    int index = column < 2 ? row : row + half;
    return row >= 0 && view && index < view->registers.count ? index : -1;
}

/* Refill a list from a table, without losing the user's place in it. */
void fill_list(HWND list, Table &table, int columns)
{
    int top = ListView_GetTopIndex(list);
    int selected = selected_item(list);

    SendMessageA(list, WM_SETREDRAW, FALSE, 0);
    ListView_DeleteAllItems(list);
    for (int i = 0; i < table.count; i++) {
        LVITEMA item = {};
        item.mask = LVIF_TEXT;
        item.iItem = i;
        item.pszText = table.rows[i].cells[0];
        SendMessageA(list, LVM_INSERTITEMA, 0, (LPARAM)&item);
        for (int c = 1; c < columns; c++) {
            item.iSubItem = c;
            item.pszText = table.rows[i].cells[c];
            SendMessageA(list, LVM_SETITEMTEXTA, (WPARAM)i, (LPARAM)&item);
        }
    }
    if (top > 0 && table.count) {
        int last = top + ListView_GetCountPerPage(list) - 1;
        ListView_EnsureVisible(list, last < table.count ? last : table.count - 1, FALSE);
        ListView_EnsureVisible(list, top < table.count ? top : table.count - 1, FALSE);
    }
    if (selected >= 0 && selected < table.count)
        ListView_SetItemState(list, selected, LVIS_SELECTED, LVIS_SELECTED);
    SendMessageA(list, WM_SETREDRAW, TRUE, 0);
    InvalidateRect(list, nullptr, TRUE);
}

/* Scroll so that an item is in the middle. */
void center_item(HWND list, int index)
{
    int count = ListView_GetItemCount(list);
    int half = ListView_GetCountPerPage(list) / 2;

    if (index < 0 || index >= count)
        return;
    ListView_EnsureVisible(list, index + half < count ? index + half : count - 1, FALSE);
    ListView_EnsureVisible(list, index > half ? index - half : 0, FALSE);
    ListView_EnsureVisible(list, index, FALSE);
}

/* ---- the source ------------------------------------------------------- */

void load_source(const char *path)
{
    if (source_file == path && !source_lines.empty())
        return;
    source_file = path;
    source_lines.clear();
    if (std::FILE *file = *path ? std::fopen(path, "rb") : nullptr) {
        std::string line;
        int c;
        while (source_lines.size() < 100000 && (c = std::fgetc(file)) != EOF) {
            if (c == '\n') {
                source_lines.push_back(line);
                line.clear();
            } else if (c == '\t') {
                line.append(4 - line.size() % 4, ' ');
            } else if (c != '\r' && line.size() < 1000) {
                line += (char)c;
            }
        }
        if (!line.empty())
            source_lines.push_back(line);
        std::fclose(file);
    }
    if (!source_lines.empty() && source_lines[0].compare(0, 3, "\xEF\xBB\xBF") == 0)
        source_lines[0].erase(0, 3);        /* the mark of a UTF-8 file */
    if (source_lines.empty()) {
        source_file.clear();
        source_lines.push_back("(no source to show: programs built with gcc -g, "
                               "or with a PDB file, have it)");
    }
    size_t longest = 0;
    for (const std::string &line : source_lines)
        longest = line.size() > longest ? line.size() : longest;
    HDC dc = GetDC(source_list);
    HGDIOBJ font = SelectObject(dc, mono_font);
    SIZE digit;
    GetTextExtentPoint32A(dc, "0", 1, &digit);
    SelectObject(dc, font);
    ReleaseDC(source_list, dc);
    source_width = (int)longest * digit.cx + scaled(16);
    ListView_SetItemCountEx(source_list, (int)source_lines.size(), 0);
    fit_last_column(source_list, 1, source_width);
}

bool same_path(const char *a, const std::string &b)
{
    return _stricmp(a, b.c_str()) == 0;
}

/* The breakpoint on a line of the file that is shown, or 0. */
int breakpoint_on_line(int line)
{
    if (!view || source_file.empty())
        return 0;
    for (int i = 0; i < view->breakpoints.count; i++) {
        const Row &row = view->breakpoints.rows[i];
        if (row.line == line && same_path(row.path, source_file))
            return row.number;
    }
    return 0;
}

int source_flags(int index)
{
    int flags = 0;
    if (view && view->source_line == index + 1 && !source_file.empty() &&
        same_path(view->source_path, source_file))
        flags |= ROW_CURRENT;
    if (breakpoint_on_line(index + 1))
        flags |= ROW_BREAKPOINT;
    return flags;
}

/* The source list keeps no text of its own: it asks for what it draws. */
void source_text(NMLVDISPINFOA *info)
{
    int index = info->item.iItem;

    if (!(info->item.mask & LVIF_TEXT) || index < 0 || index >= (int)source_lines.size())
        return;
    if (info->item.iSubItem == 0) {
        int flags = source_flags(index);
        std::snprintf(info->item.pszText, (size_t)info->item.cchTextMax, "%c%c %d",
                      flags & ROW_BREAKPOINT ? '*' : ' ',
                      flags & ROW_CURRENT ? '>' : ' ', index + 1);
    } else {
        lstrcpynA(info->item.pszText, source_lines[(size_t)index].c_str(),
                  info->item.cchTextMax);
    }
}

void show_source_at(const Row &row)
{
    if (!row.path[0])
        return;
    load_source(row.path);
    ListView_SetItemState(source_list, row.line - 1, LVIS_SELECTED | LVIS_FOCUSED,
                          LVIS_SELECTED | LVIS_FOCUSED);
    center_item(source_list, row.line - 1);
    InvalidateRect(source_list, nullptr, TRUE);
}

/* ---- showing a stop --------------------------------------------------- */

int current_index(const Table &table)
{
    for (int i = 0; i < table.count; i++)
        if (table.rows[i].flags & ROW_CURRENT)
            return i;
    return -1;
}

unsigned long long current_address(const View *shown)
{
    int index = shown ? current_index(shown->code) : -1;
    return index < 0 ? 0 : shown->code.rows[index].address;
}

void set_status(const char *text)
{
    SendMessageA(status_bar, SB_SETTEXTA, 0, (LPARAM)text);
}

void update_buttons()
{
    for (int i = 0; i < BUTTON_COUNT; i++) {
        bool enabled = !ended && !closing;
        if (BUTTONS[i].id == ID_PAUSE)
            enabled = enabled && running_shown;
        else if (BUTTONS[i].id == ID_RESTART)
            enabled = enabled && !attached;
        else if (BUTTONS[i].id != ID_STOP)
            enabled = enabled && !running_shown;
        EnableWindow(buttons[i], enabled);
    }
}

void show_view(View *next)
{
    View *old = view;
    view = next;

    /* follow the program when it has moved, else leave the user's place alone */
    bool moved = !old || ran_since_view ||
                 current_address(old) != current_address(view) ||
                 std::strcmp(old->source_path, view->source_path) != 0 ||
                 old->source_focus != view->source_focus;

    ran_since_view = false;
    fill_registers(view->registers);
    fill_list(stack_list, view->stack, 4);
    fill_list(variable_list, view->variables, 3);
    fill_list(thread_list, view->threads, 4);
    fill_list(breakpoint_list, view->breakpoints, 5);
    fill_list(memory_list, view->memory, 3);
    fill_list(code_list, view->code, 3);
    if (moved) {
        ListView_SetItemState(code_list, -1, 0, LVIS_SELECTED | LVIS_FOCUSED);
        center_item(code_list, current_index(view->code));
        load_source(view->source_path);
        ListView_SetItemState(source_list, -1, 0, LVIS_SELECTED | LVIS_FOCUSED);
        center_item(source_list, view->source_focus - 1);
    }
    InvalidateRect(source_list, nullptr, TRUE);
    set_status(view->status);
    view_free(old);
}

/* The session is over: what the panels showed is gone. */
void clear_panels()
{
    HWND lists[] = { register_list, stack_list, variable_list, thread_list,
                     breakpoint_list, memory_list, code_list };
    for (HWND list : lists)
        ListView_DeleteAllItems(list);
    if (view) {
        view->source_line = 0;
        view->code.count = view->breakpoints.count = view->stack.count = 0;
        view->registers.count = view->threads.count = view->memory.count = 0;
        view->variables.count = 0;
    }
    InvalidateRect(source_list, nullptr, TRUE);
}

void append_log(const std::string &text)
{
    std::string windows_text;
    windows_text.reserve(text.size() + 32);
    for (char c : text) {
        if (c == '\n')
            windows_text += '\r';
        if (c != '\r')
            windows_text += c;
    }

    int length = GetWindowTextLengthA(log_box);
    if (length + windows_text.size() > LOG_LIMIT) {     /* forget the oldest */
        SendMessageA(log_box, EM_SETSEL, 0, (LPARAM)(length > (int)LOG_LIMIT / 2
                                                     ? length - (int)LOG_LIMIT / 2 : length));
        SendMessageA(log_box, EM_REPLACESEL, FALSE, (LPARAM)"");
        length = GetWindowTextLengthA(log_box);
    }
    SendMessageA(log_box, EM_SETSEL, (WPARAM)length, (LPARAM)length);
    SendMessageA(log_box, EM_REPLACESEL, FALSE, (LPARAM)windows_text.c_str());
    SendMessageA(log_box, EM_SCROLLCARET, 0, 0);
}

/* ---- giving commands --------------------------------------------------- */

/* Hand the debugger its next command, if it is waiting for one. */
bool send_command(const std::string &text)
{
    if (!stopped || ended || closing)
        return false;
    stopped = false;
    EnterCriticalSection(&lock);
    commands.push_back(text);
    LeaveCriticalSection(&lock);
    WakeConditionVariable(&command_ready);
    return true;
}

void toggle_source_line(int line)
{
    if (source_file.empty() || line < 1)
        return;
    if (int number = breakpoint_on_line(line)) {
        send_command("d " + std::to_string(number));
        return;
    }
    std::string path = source_file;
    if (path.size() > 480)                      /* too long for one command */
        path.erase(0, path.find_last_of("/\\") + 1);
    send_command("\1l " + std::to_string(line) + " " + path);
}

void toggle_instruction(int index)
{
    if (!view || index < 0 || index >= view->code.count)
        return;
    unsigned long long address = view->code.rows[index].address;
    for (int i = 0; i < view->breakpoints.count; i++) {
        if (view->breakpoints.rows[i].address == address) {
            send_command("d " + std::to_string(view->breakpoints.rows[i].number));
            return;
        }
    }
    char command[40];
    std::snprintf(command, sizeof command, "b 0x%llx", address);
    send_command(command);
}

/* F9: the selected instruction or line, or else the line the program is at. */
void toggle_here()
{
    if (GetFocus() == code_list && selected_item(code_list) >= 0) {
        toggle_instruction(selected_item(code_list));
        return;
    }
    int index = selected_item(source_list);
    if (index >= 0)
        toggle_source_line(index + 1);
    else if (view && same_path(view->source_path, source_file))
        toggle_source_line(view->source_line);
}

/* For "q" and "restart", which also work while the program runs. */
void stop_and_send(const char *command)
{
    if (ended)
        return;
    if (stopped) {
        send_command(command);
    } else {                                    /* pause it first */
        when_stopped = command;
        gui_pause();
        SetTimer(main_window, TIMER_RETRY, RETRY_MS, nullptr);
    }
}

void on_action(int id)
{
    if (id == ID_PAUSE) {
        if (!ended && !stopped)
            gui_pause();
    } else if (id == ID_STOP) {
        stop_and_send("q");
    } else if (id == ID_RESTART) {
        if (!attached)
            stop_and_send("restart");
    } else if (id == ID_TOGGLE) {
        toggle_here();
    } else {
        for (const Button &button : BUTTONS)
            if (button.id == id && button.command)
                send_command(button.command);
    }
}

void send_typed()
{
    char text[480];
    GetWindowTextA(command_box, text, sizeof text);
    if (!*text)
        return;
    if (!send_command(text)) {                  /* the text stays in the box */
        if (ended)
            append_log("the session is over\n");
        else if (running_shown)
            append_log("the program is running: pause it first (F6)\n");
        return;
    }
    history.push_back(text);
    history_at = history.size();
    SetWindowTextA(command_box, "");
}

void set_command_text(const std::string &text)
{
    SetWindowTextA(command_box, text.c_str());
    SetFocus(command_box);
    SendMessageA(command_box, EM_SETSEL, (WPARAM)text.size(), (LPARAM)text.size());
}

/* Enter in the two text boxes; up and down recall earlier commands. */
LRESULT CALLBACK box_procedure(HWND box, UINT message, WPARAM wparam, LPARAM lparam)
{
    if (message == WM_CHAR && (wparam == '\r' || wparam == '\n'))
        return 0;                               /* no beep */
    if (message == WM_KEYDOWN && wparam == VK_RETURN) {
        if (box == command_box) {
            send_typed();
        } else {
            char where[200];
            GetWindowTextA(box, where, sizeof where);
            send_command(std::string("\1m ") + where);
        }
        return 0;
    }
    if (message == WM_KEYDOWN && box == command_box &&
        (wparam == VK_UP || wparam == VK_DOWN)) {
        if (wparam == VK_UP && history_at > 0)
            history_at--;
        else if (wparam == VK_DOWN && history_at < history.size())
            history_at++;
        set_command_text(history_at < history.size() ? history[history_at] : "");
        return 0;
    }
    return CallWindowProcA(edit_procedure, box, message, wparam, lparam);
}

/* ---- the window ------------------------------------------------------- */

void show_tab(int index)
{
    HWND pages[] = { stack_list, variable_list, thread_list, breakpoint_list,
                     memory_list };
    for (int i = 0; i < TAB_COUNT; i++)
        ShowWindow(pages[i], i == index ? SW_SHOW : SW_HIDE);
    ShowWindow(memory_where, index == TAB_COUNT - 1 ? SW_SHOW : SW_HIDE);
}

void create_controls()
{
    for (int i = 0; i < BUTTON_COUNT; i++)
        buttons[i] = make_child("BUTTON", BUTTONS[i].text, WS_VISIBLE | WS_TABSTOP,
                                BUTTONS[i].id, ui_font);

    source_list = make_list(ID_SOURCE, LVS_OWNERDATA);
    add_column(source_list, 0, "line", 70);
    add_column(source_list, 1, "source", 600);
    code_list = make_list(ID_CODE);
    add_column(code_list, 0, "address", 140);
    add_column(code_list, 1, "function", 190);
    add_column(code_list, 2, "instruction", 380);
    register_list = make_list(ID_REGISTERS);
    add_column(register_list, 0, "register", 70);
    add_column(register_list, 1, "value", 150);
    add_column(register_list, 2, "register", 70);
    add_column(register_list, 3, "value", 150);

    tabs = make_child(WC_TABCONTROLA, "", WS_VISIBLE | WS_CLIPSIBLINGS | WS_TABSTOP,
                      ID_TABS, ui_font);
    for (int i = 0; i < TAB_COUNT; i++) {
        TCITEMA item = {};
        item.mask = TCIF_TEXT;
        item.pszText = const_cast<char *>(TAB_NAMES[i]);
        SendMessageA(tabs, TCM_INSERTITEMA, (WPARAM)i, (LPARAM)&item);
    }
    stack_list = make_list(ID_STACK);
    add_column(stack_list, 0, "#", 40);
    add_column(stack_list, 1, "function", 180);
    add_column(stack_list, 2, "source", 110);
    add_column(stack_list, 3, "address", 130);
    variable_list = make_list(ID_VARIABLES);
    add_column(variable_list, 0, "name", 120);
    add_column(variable_list, 1, "value", 230);
    add_column(variable_list, 2, "type", 110);
    thread_list = make_list(ID_THREADS);
    add_column(thread_list, 0, "thread", 60);
    add_column(thread_list, 1, "id", 60);
    add_column(thread_list, 2, "function", 190);
    add_column(thread_list, 3, "source", 130);
    breakpoint_list = make_list(ID_BREAKPOINTS);
    add_column(breakpoint_list, 0, "#", 30);
    add_column(breakpoint_list, 1, "where", 140);
    add_column(breakpoint_list, 2, "detail", 90);
    add_column(breakpoint_list, 3, "source", 100);
    add_column(breakpoint_list, 4, "address", 130);
    memory_where = make_child("EDIT", "", WS_TABSTOP | ES_AUTOHSCROLL, ID_MEMORY_WHERE,
                              mono_font, WS_EX_CLIENTEDGE);
    SendMessageW(memory_where, EM_SETCUEBANNER, TRUE,
                 (LPARAM)L"address or name, then Enter");
    memory_list = make_list(ID_MEMORY);
    add_column(memory_list, 0, "address", 140);
    add_column(memory_list, 1, "bytes", 200);
    add_column(memory_list, 2, "text", 90);

    log_box = make_child("EDIT", "", WS_VISIBLE | WS_VSCROLL | ES_MULTILINE |
                         ES_READONLY | ES_AUTOVSCROLL, ID_LOG, mono_font, WS_EX_CLIENTEDGE);
    SendMessageA(log_box, EM_SETLIMITTEXT, (WPARAM)(2 * LOG_LIMIT), 0);
    command_box = make_child("EDIT", "", WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL,
                             ID_COMMAND, mono_font, WS_EX_CLIENTEDGE);
    SendMessageA(command_box, EM_SETLIMITTEXT, 470, 0);
    SendMessageW(command_box, EM_SETCUEBANNER, TRUE,
                 (LPARAM)L"any (hs) command, for example: b main   x $rsp 64   h for help");
    edit_procedure = (WNDPROC)SetWindowLongPtrA(command_box, GWLP_WNDPROC,
                                                (LONG_PTR)box_procedure);
    SetWindowLongPtrA(memory_where, GWLP_WNDPROC, (LONG_PTR)box_procedure);

    status_bar = make_child(STATUSCLASSNAMEA, "", WS_VISIBLE | SBARS_SIZEGRIP,
                            ID_STATUS, ui_font);
    show_tab(0);
}

void place(HWND window, int x, int y, int width, int height)
{
    SetWindowPos(window, HWND_TOP, x, y, width > 0 ? width : 0, height > 0 ? height : 0,
                 SWP_NOACTIVATE);
}

void layout()
{
    RECT client, status;
    GetClientRect(main_window, &client);
    SendMessageA(status_bar, WM_SIZE, 0, 0);
    GetWindowRect(status_bar, &status);

    int gap = scaled(4), button_height = scaled(28), line = scaled(24);
    int width = client.right, height = client.bottom - (status.bottom - status.top);
    int x = gap;
    for (int i = 0; i < BUTTON_COUNT; i++) {
        place(buttons[i], x, gap, scaled(BUTTONS[i].width), button_height);
        x += scaled(BUTTONS[i].width) + gap;
    }

    int top = button_height + 2 * gap;
    int log_height = height * 24 / 100;
    int middle = height - top - log_height - line - 3 * gap;
    int left = width * 60 / 100;
    int source_height = middle * 55 / 100;
    place(source_list, gap, top, left - 2 * gap, source_height);
    place(code_list, gap, top + source_height + gap, left - 2 * gap,
          middle - source_height - gap);

    int right_width = width - left - gap;
    int register_height = scaled(212);          /* room for all of them */
    int tab_top = top + register_height + gap;
    place(register_list, left, top, right_width, register_height);
    SetWindowPos(tabs, HWND_BOTTOM, left, tab_top, right_width, top + middle - tab_top,
                 SWP_NOACTIVATE);
    RECT page = { left, tab_top, left + right_width, top + middle };
    TabCtrl_AdjustRect(tabs, FALSE, &page);
    HWND pages[] = { stack_list, variable_list, thread_list, breakpoint_list };
    for (HWND list : pages)
        place(list, page.left, page.top, page.right - page.left, page.bottom - page.top);
    place(memory_where, page.left, page.top, page.right - page.left, line);
    place(memory_list, page.left, page.top + line, page.right - page.left,
          page.bottom - page.top - line);

    place(log_box, gap, top + middle + gap, width - 2 * gap, log_height);
    place(command_box, gap, top + middle + log_height + 2 * gap, width - 2 * gap, line);

    fit_last_column(source_list, 1, source_width);
    fit_last_column(code_list, 2, scaled(260));
    fit_last_column(register_list, 3, scaled(150));
}

/* Marks the current line, breakpoints and changed registers. */
LRESULT custom_draw(NMLVCUSTOMDRAW *draw)
{
    if (draw->nmcd.dwDrawStage == CDDS_PREPAINT)
        return CDRF_NOTIFYITEMDRAW;

    int index = (int)draw->nmcd.dwItemSpec, flags = 0;
    if (draw->nmcd.hdr.idFrom == ID_REGISTERS) {
        if (draw->nmcd.dwDrawStage == CDDS_ITEMPREPAINT)
            return CDRF_NOTIFYSUBITEMDRAW;
        int changed = register_at(index, draw->iSubItem);
        draw->clrText = changed >= 0 && (view->registers.rows[changed].flags & ROW_CHANGED)
                        ? RGB(200, 0, 0) : GetSysColor(COLOR_WINDOWTEXT);
        return CDRF_NEWFONT;
    }
    if (draw->nmcd.dwDrawStage != CDDS_ITEMPREPAINT)
        return CDRF_DODEFAULT;

    Table *table = nullptr;
    switch (draw->nmcd.hdr.idFrom) {
    case ID_SOURCE:      flags = source_flags(index); break;
    case ID_CODE:        table = view ? &view->code : nullptr; break;
    case ID_THREADS:     table = view ? &view->threads : nullptr; break;
    case ID_VARIABLES:   table = view ? &view->variables : nullptr; break;
    }
    if (table && index >= 0 && index < table->count)
        flags = table->rows[index].flags;

    if (flags & ROW_CURRENT)
        draw->clrTextBk = flags & ROW_BREAKPOINT ? RGB(255, 190, 110) : RGB(255, 238, 140);
    else if (flags & ROW_BREAKPOINT)
        draw->clrTextBk = RGB(255, 196, 196);
    if (draw->nmcd.hdr.idFrom == ID_VARIABLES)
        draw->clrText = flags & ROW_CHANGED ? RGB(200, 0, 0) : GetSysColor(COLOR_WINDOWTEXT);
    return CDRF_NEWFONT;
}

void on_double_click(UINT_PTR id, int index, int column)
{
    if (!view || index < 0)
        return;
    switch (id) {
    case ID_SOURCE:
        toggle_source_line(index + 1);
        break;
    case ID_CODE:
        toggle_instruction(index);
        break;
    case ID_REGISTERS:
        index = register_at(index, column);
        if (index >= 0)
            set_command_text(std::string("set ") + view->registers.rows[index].cells[0] + " ");
        break;
    case ID_STACK:
        if (index < view->stack.count) {
            show_source_at(view->stack.rows[index]);
            send_command("\1f " + std::to_string(index));
        }
        break;
    case ID_VARIABLES:
        if (index < view->variables.count && view->variables.rows[index].number)
            set_command_text(std::string("set ") + view->variables.rows[index].cells[0] + " ");
        break;
    case ID_THREADS:
        if (index < view->threads.count)
            send_command("t " + std::to_string(view->threads.rows[index].number));
        break;
    case ID_BREAKPOINTS:
        if (index < view->breakpoints.count)
            show_source_at(view->breakpoints.rows[index]);
        break;
    }
}

LRESULT on_notify(NMHDR *header)
{
    bool is_list = header->idFrom == ID_SOURCE || header->idFrom == ID_CODE ||
                   header->idFrom == ID_REGISTERS || header->idFrom == ID_STACK ||
                   header->idFrom == ID_THREADS || header->idFrom == ID_BREAKPOINTS ||
                   header->idFrom == ID_MEMORY || header->idFrom == ID_VARIABLES;

    if (header->code == NM_CUSTOMDRAW && is_list) {
        return custom_draw((NMLVCUSTOMDRAW *)header);
    } else if (header->code == LVN_GETDISPINFOA && header->idFrom == ID_SOURCE) {
        source_text((NMLVDISPINFOA *)header);
    } else if (header->code == NM_DBLCLK && is_list) {
        NMITEMACTIVATE *item = (NMITEMACTIVATE *)header;
        on_double_click(header->idFrom, item->iItem, item->iSubItem);
    } else if (header->code == LVN_KEYDOWN && header->idFrom == ID_BREAKPOINTS) {
        int index = selected_item(breakpoint_list);
        if (((NMLVKEYDOWN *)header)->wVKey == VK_DELETE && view && index >= 0 &&
            index < view->breakpoints.count)
            send_command("d " + std::to_string(view->breakpoints.rows[index].number));
    } else if (header->code == TCN_SELCHANGE && header->idFrom == ID_TABS) {
        show_tab(TabCtrl_GetCurSel(tabs));
    }
    return 0;
}

/* Tell the debugger to give up, and close when it has. */
void close_down()
{
    if (ended) {
        DestroyWindow(main_window);
        return;
    }
    closing = true;
    EnterCriticalSection(&lock);
    no_more_commands = true;
    LeaveCriticalSection(&lock);
    WakeConditionVariable(&command_ready);
    gui_pause();
    close_started = GetTickCount64();
    SetTimer(main_window, TIMER_RETRY, RETRY_MS, nullptr);
    set_status("Closing...");
    update_buttons();
}

void on_timer(UINT_PTR timer)
{
    if (timer == TIMER_SLOW) {
        KillTimer(main_window, TIMER_SLOW);
        if (!stopped && !ended && !closing) {
            running_shown = true;
            set_status("Running... press Pause (F6) to stop it");
            update_buttons();
        }
    } else if (timer == TIMER_RETRY) {
        /* a pause asked for too early is lost: ask again until it lands */
        if (closing && (ended || GetTickCount64() - close_started > CLOSE_MS))
            DestroyWindow(main_window);
        else if (!ended && (closing || when_stopped) && !stopped)
            gui_pause();
        else if (!closing)
            KillTimer(main_window, TIMER_RETRY);
    }
}

void on_running()
{
    stopped = false;
    ran_since_view = true;
    SetTimer(main_window, TIMER_SLOW, SLOW_MS, nullptr);
}

LRESULT CALLBACK window_procedure(HWND window, UINT message, WPARAM wparam, LPARAM lparam)
{
    switch (message) {
    case WM_CREATE:
        main_window = window;
        create_controls();
        return 0;
    case WM_SIZE:
        layout();
        return 0;
    case WM_GETMINMAXINFO:
        ((MINMAXINFO *)lparam)->ptMinTrackSize = { scaled(980), scaled(600) };
        return 0;
    case WM_COMMAND:
        if (LOWORD(wparam) >= ID_CONTINUE && LOWORD(wparam) <= ID_RESTART) {
            on_action(LOWORD(wparam));
            if (lparam)                         /* a click: keys must still work */
                SetFocus(source_list);
        }
        return 0;
    case WM_NOTIFY:
        return on_notify((NMHDR *)lparam);
    case WM_CTLCOLORSTATIC:                     /* the log is white, not grey */
        if ((HWND)lparam == log_box) {
            SetBkColor((HDC)wparam, GetSysColor(COLOR_WINDOW));
            return (LRESULT)GetSysColorBrush(COLOR_WINDOW);
        }
        break;
    case WM_TIMER:
        on_timer(wparam);
        return 0;
    case MESSAGE_OUTPUT: {
        std::string text;
        EnterCriticalSection(&lock);
        text.swap(output);
        output_posted = false;
        LeaveCriticalSection(&lock);
        append_log(text);
        return 0;
    }
    case MESSAGE_VIEW:
        stopped = true;
        running_shown = false;
        KillTimer(main_window, TIMER_SLOW);
        show_view((View *)lparam);
        update_buttons();
        if (const char *command = when_stopped) {
            when_stopped = nullptr;
            send_command(command);
        }
        return 0;
    case MESSAGE_RUNNING:
        on_running();
        return 0;
    case MESSAGE_ENDED:
        ended = true;
        stopped = running_shown = false;
        KillTimer(main_window, TIMER_SLOW);
        if (closing) {
            DestroyWindow(main_window);
        } else {
            clear_panels();
            set_status("The session is over: the messages say how it ended");
            update_buttons();
        }
        return 0;
    case WM_CLOSE:
        close_down();
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcA(window, message, wparam, lparam);
}

unsigned __stdcall debugger_thread(void *argument)
{
    int result = gui_session((const Request *)argument);
    PostMessageA(main_window, MESSAGE_ENDED, (WPARAM)result, 0);
    return 0;
}

bool pick_program(char *path, DWORD size)
{
    OPENFILENAMEA dialog = {};
    dialog.lStructSize = sizeof dialog;
    dialog.lpstrFilter = "Programs (*.exe)\0*.exe\0All files\0*.*\0";
    dialog.lpstrFile = path;
    dialog.nMaxFile = size;
    dialog.lpstrTitle = "haltscope: choose a program to debug";
    dialog.Flags = OFN_FILEMUSTEXIST | OFN_HIDEREADONLY;
    path[0] = '\0';
    return GetOpenFileNameA(&dialog) != 0;
}

void create_fonts()
{
    HDC screen = GetDC(nullptr);
    dpi = GetDeviceCaps(screen, LOGPIXELSY);
    ReleaseDC(nullptr, screen);

    mono_font = CreateFontA(-scaled(13), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                            DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                            CLEARTYPE_QUALITY, FIXED_PITCH | FF_MODERN, "Consolas");
    NONCLIENTMETRICSA metrics = {};
    metrics.cbSize = sizeof metrics;
    SystemParametersInfoA(SPI_GETNONCLIENTMETRICS, sizeof metrics, &metrics, 0);
    ui_font = CreateFontIndirectA(&metrics.lfMessageFont);
}

} // namespace

/* ---- called by the debugger's thread ----------------------------------- */

void window_output(const char *text)
{
    EnterCriticalSection(&lock);
    output += text;
    if (output.size() > LOG_LIMIT)
        output.erase(0, output.size() - LOG_LIMIT);
    bool post = !output_posted;
    output_posted = true;
    LeaveCriticalSection(&lock);
    if (post)
        PostMessageA(main_window, MESSAGE_OUTPUT, 0, 0);
}

void window_show(View *next)
{
    if (!PostMessageA(main_window, MESSAGE_VIEW, 0, (LPARAM)next))
        view_free(next);
}

int window_next_command(char *line, size_t size)
{
    int have = 0;

    EnterCriticalSection(&lock);
    while (commands.empty() && !no_more_commands)
        SleepConditionVariableCS(&command_ready, &lock, INFINITE);
    if (!no_more_commands) {
        std::snprintf(line, size, "%s", commands.front().c_str());
        commands.pop_front();
        have = 1;
    }
    LeaveCriticalSection(&lock);
    return have;
}

void window_running(void)
{
    PostMessageA(main_window, MESSAGE_RUNNING, 0, 0);
}

/* ---- the whole thing --------------------------------------------------- */

int window_main(const Request *asked)
{
    static Request request = *asked;
    attached = asked->process_id != 0;
    static char picked[MAX_PATH], quoted[MAX_PATH + 3];
    char title[MAX_PATH + 40];

    if (!request.process_id && !request.command_line) {
        if (!pick_program(picked, sizeof picked))
            return 0;
        std::snprintf(quoted, sizeof quoted, "\"%s\"", picked);
        request.program = picked;
        request.command_line = quoted;
        /* it starts in its own folder, as when it is double-clicked */
        std::string folder = picked;
        folder.erase(folder.find_last_of("\\/") + 1);
        SetCurrentDirectoryA(folder.c_str());
    }
    const char *what = request.command_line;
    if (picked[0]) {                            /* just the name of the file */
        const char *slash = std::strrchr(picked, '\\');
        what = slash ? slash + 1 : picked;
    }
    if (request.process_id)
        std::snprintf(title, sizeof title, "haltscope - process %lu", request.process_id);
    else
        std::snprintf(title, sizeof title, "haltscope - %.*s", MAX_PATH, what);

    INITCOMMONCONTROLSEX controls = { sizeof controls,
        ICC_LISTVIEW_CLASSES | ICC_TAB_CLASSES | ICC_BAR_CLASSES | ICC_STANDARD_CLASSES };
    InitCommonControlsEx(&controls);
    InitializeCriticalSection(&lock);
    create_fonts();

    WNDCLASSEXA window_class = {};
    window_class.cbSize = sizeof window_class;
    window_class.lpfnWndProc = window_procedure;
    window_class.hInstance = GetModuleHandleA(nullptr);
    window_class.hCursor = LoadCursorA(nullptr, IDC_ARROW);
    window_class.hIcon = LoadIconA(nullptr, IDI_APPLICATION);
    window_class.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    window_class.lpszClassName = "haltscope_window";
    RegisterClassExA(&window_class);

    RECT screen;
    SystemParametersInfoA(SPI_GETWORKAREA, 0, &screen, 0);
    int width = scaled(1280), height = scaled(820);
    if (width > screen.right - screen.left)
        width = screen.right - screen.left;
    if (height > screen.bottom - screen.top)
        height = screen.bottom - screen.top;
    CreateWindowExA(0, window_class.lpszClassName, title,
                    WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN, CW_USEDEFAULT, CW_USEDEFAULT,
                    width, height, nullptr, nullptr, window_class.hInstance, nullptr);
    if (!main_window)
        return 1;
    ShowWindow(main_window, SW_SHOWDEFAULT);
    SetFocus(command_box);
    set_status("Starting...");

    ACCEL keys[] = {
        { FVIRTKEY, VK_F5, ID_CONTINUE },
        { FVIRTKEY | FSHIFT, VK_F5, ID_STOP },
        { FVIRTKEY, VK_F6, ID_PAUSE },
        { FVIRTKEY, VK_F7, ID_STEP_INSTRUCTION },
        { FVIRTKEY, VK_F8, ID_NEXT_INSTRUCTION },
        { FVIRTKEY, VK_F9, ID_TOGGLE },
        { FVIRTKEY, VK_F10, ID_NEXT },
        { FVIRTKEY, VK_F11, ID_STEP },
        { FVIRTKEY | FSHIFT, VK_F11, ID_FINISH },
        { FVIRTKEY | FCONTROL | FSHIFT, VK_F5, ID_RESTART },
    };
    HACCEL accelerators = CreateAcceleratorTableA(keys, sizeof keys / sizeof keys[0]);

    on_running();
    update_buttons();
    HANDLE thread = (HANDLE)_beginthreadex(nullptr, 0, debugger_thread, &request, 0, nullptr);
    if (!thread)
        return 1;

    MSG message;
    while (GetMessageA(&message, nullptr, 0, 0) > 0) {
        if (!TranslateAcceleratorA(main_window, accelerators, &message)) {
            TranslateMessage(&message);
            DispatchMessageA(&message);
        }
    }

    /* a stuck session ends with us, and with it a program we had started */
    if (WaitForSingleObject(thread, 3000) != WAIT_OBJECT_0)
        ExitProcess(0);
    CloseHandle(thread);
    view_free(view);
    return 0;
}
