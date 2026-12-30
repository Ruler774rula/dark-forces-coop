#include "installer_core.h"
#include "resource.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <commctrl.h>
#include <fcntl.h>
#include <io.h>
#include <objbase.h>
#include <shellapi.h>
#include <shobjidl.h>

#include <array>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

// A classic Windows setup wizard. The same program without a payload is the uninstaller.
namespace {

using namespace df_installer;

constexpr UINT kMsgProgress = WM_APP + 1;
constexpr UINT kMsgFinished = WM_APP + 2;
constexpr UINT_PTR kCheckTimer = 1;
constexpr const wchar_t* kLaunchUrl = L"steam://rungameid/2292260";

enum Page { Welcome, Maintenance, Folder, Components, Remove, Progress, Finish, PageCount };

struct PageInfo {
    int dialog;
    Msg title, subtitle; // of the white header. The first and last pages fill the window instead.
    [[nodiscard]] bool full() const { return dialog == IDD_WELCOME || dialog == IDD_FINISH; }
};
constexpr std::array<PageInfo, PageCount> kPages{{
    {IDD_WELCOME, Msg::AppTitle, Msg::AppTitle},
    {IDD_MAINTENANCE, Msg::MaintenanceTitle, Msg::MaintenanceSubtitle},
    {IDD_FOLDER, Msg::FolderTitle, Msg::FolderSubtitle},
    {IDD_COMPONENTS, Msg::ComponentsTitle, Msg::ComponentsSubtitle},
    {IDD_REMOVE, Msg::RemoveTitle, Msg::RemoveSubtitle},
    {IDD_PROGRESS, Msg::InstallingTitle, Msg::InstallingSubtitle},
    {IDD_FINISH, Msg::FinishTitle, Msg::FinishTitle},
}};

struct Label {
    Page page;
    int control;
    Msg text;
};
constexpr std::array kLabels{
    Label{Welcome, IDC_TITLE, Msg::WelcomeTitle},
    Label{Maintenance, IDC_UPDATE, Msg::MaintenanceUpdate},
    Label{Maintenance, IDC_UPDATE_NOTE, Msg::MaintenanceUpdateNote},
    Label{Maintenance, IDC_REMOVE, Msg::MaintenanceRemove},
    Label{Maintenance, IDC_REMOVE_NOTE, Msg::MaintenanceRemoveNote},
    Label{Folder, IDC_BODY, Msg::FolderBody},
    Label{Folder, IDC_FOLDER_GROUP, Msg::FolderGroup},
    Label{Folder, IDC_BROWSE, Msg::Browse},
    Label{Components, IDC_BODY, Msg::ComponentsBody},
    Label{Components, IDC_MOD, Msg::ComponentMod},
    Label{Components, IDC_MOD_NOTE, Msg::ComponentModNote},
    Label{Components, IDC_MAPS, Msg::ComponentMaps},
    Label{Components, IDC_MAPS_NOTE, Msg::ComponentMapsNote},
    Label{Remove, IDC_BODY, Msg::RemoveBody},
    Label{Remove, IDC_FOLDER_GROUP, Msg::FolderGroup},
    Label{Finish, IDC_LAUNCH, Msg::FinishLaunch},
};
constexpr std::array kComponents{IDC_MOD, IDC_MAPS};

struct Step {
    int percent{};
    std::wstring text;
    bool logged{};
};

struct Wizard {
    bool uninstaller{};
    std::filesystem::path gameDir;
    HWND frame{};
    std::array<HWND, PageCount> pages{};
    Page page{Welcome};
    std::vector<Page> history;
    bool removing{};
    ActionResult result;
    HFONT boldFont{}, titleFont{};
    HBITMAP banner{};
};
Wizard* gWizard{}; // one wizard per process

std::wstring ControlText(HWND control) {
    std::wstring text(static_cast<std::size_t>(GetWindowTextLengthW(control)) + 1, L'\0');
    text.resize(static_cast<std::size_t>(GetWindowTextW(control, text.data(), static_cast<int>(text.size()))));
    return text;
}

void SetText(HWND dialog, int control, const std::wstring& text) {
    const HWND window = GetDlgItem(dialog, control);
    if (ControlText(window) != text) SetWindowTextW(window, text.c_str()); // no flicker from the timer
}

bool Checked(HWND dialog, int control) { return IsDlgButtonChecked(dialog, control) == BST_CHECKED; }

HFONT MakeFont(HWND dialog, int points, LONG weight) {
    LOGFONTW font{};
    GetObjectW(reinterpret_cast<HFONT>(SendMessageW(dialog, WM_GETFONT, 0, 0)), sizeof(font), &font);
    const HDC dc = GetDC(dialog);
    font.lfHeight = -MulDiv(points, GetDeviceCaps(dc, LOGPIXELSY), 72);
    ReleaseDC(dialog, dc);
    font.lfWeight = weight;
    return CreateFontIndirectW(&font);
}

// The picture is stored at twice its size. Shrink it smoothly to what this screen needs.
HBITMAP MakeBanner(HWND control) {
    RECT area{};
    GetClientRect(control, &area);
    const auto source = static_cast<HBITMAP>(
        LoadImageW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(IDB_BANNER), IMAGE_BITMAP, 0, 0, LR_CREATEDIBSECTION));
    BITMAP info{};
    if (!source || !GetObjectW(source, sizeof(info), &info)) return nullptr;
    const HDC screen = GetDC(nullptr), from = CreateCompatibleDC(screen), to = CreateCompatibleDC(screen);
    const HBITMAP scaled = CreateCompatibleBitmap(screen, area.right, area.bottom);
    const auto oldFrom = SelectObject(from, source), oldTo = SelectObject(to, scaled);
    SetStretchBltMode(to, HALFTONE);
    SetBrushOrgEx(to, 0, 0, nullptr);
    StretchBlt(to, 0, 0, area.right, area.bottom, from, 0, 0, info.bmWidth, info.bmHeight, SRCCOPY);
    SelectObject(from, oldFrom);
    SelectObject(to, oldTo);
    DeleteDC(from);
    DeleteDC(to);
    ReleaseDC(nullptr, screen);
    DeleteObject(source);
    return scaled;
}

std::wstring BrowseForFolder(HWND owner, const std::wstring& start) {
    IFileOpenDialog* dialog = nullptr;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog)))) return {};
    DWORD options = 0;
    dialog->GetOptions(&options);
    dialog->SetOptions(options | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
    dialog->SetTitle(Tr(Msg::FolderBrowseTitle));
    IShellItem* item = nullptr;
    if (!start.empty() && SUCCEEDED(SHCreateItemFromParsingName(start.c_str(), nullptr, IID_PPV_ARGS(&item)))) {
        dialog->SetFolder(item);
        item->Release();
    }
    std::wstring chosen;
    if (SUCCEEDED(dialog->Show(owner)) && SUCCEEDED(dialog->GetResult(&item))) {
        PWSTR path = nullptr;
        if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path))) {
            chosen = path;
            CoTaskMemFree(path);
        }
        item->Release();
    }
    dialog->Release();
    return chosen;
}

// Keeps the buttons and the folder message right for the current page.
void Refresh() {
    auto& w = *gWizard;
    const HWND page = w.pages[w.page];
    bool next = true;
    if (w.page == Folder) {
        Msg status = Msg::FolderReady;
        switch (CheckGameDir(ControlText(GetDlgItem(page, IDC_FOLDER)))) {
            case FolderProblem::None: break;
            case FolderProblem::Empty: status = Msg::FolderEmpty; break;
            case FolderProblem::Missing: status = Msg::FolderMissing; break;
            case FolderProblem::NotGame: status = Msg::FolderNotGame; break;
        }
        next = status == Msg::FolderReady;
        if (next && IsGameRunning()) {
            status = Msg::GameRunning;
            next = false;
        }
        SetText(page, IDC_STATUS, Tr(status));
    } else if (w.page == Components) {
        next = false;
        for (const int id : kComponents) next = next || Checked(page, id);
    }
    const bool busy = w.page == Progress;
    const HWND ok = GetDlgItem(w.frame, IDOK);
    if (GetFocus() == ok && (busy || !next)) SetFocus(w.frame);
    EnableWindow(ok, next && !busy);
    EnableWindow(GetDlgItem(w.frame, IDC_BACK), !busy && !w.history.empty() && !(w.page == Finish && w.result.ok));
    const bool closable = !busy && w.page != Finish;
    EnableWindow(GetDlgItem(w.frame, IDCANCEL), closable);
    EnableMenuItem(GetSystemMenu(w.frame, FALSE), SC_CLOSE, busy ? MF_GRAYED : MF_ENABLED);
}

void ShowPage(Page page) {
    auto& w = *gWizard;
    const PageInfo& info = kPages[page];
    const bool uninstall = page == Remove || (page == Progress && w.removing);
    ShowWindow(w.pages[w.page], SW_HIDE);
    w.page = page;

    const bool swap = page == Progress && w.removing;
    SetText(w.frame, IDC_TITLE, Tr(swap ? Msg::RemovingTitle : info.title));
    SetText(w.frame, IDC_SUBTITLE, Tr(swap ? Msg::RemovingSubtitle : info.subtitle));
    for (const int id : {IDC_TITLE, IDC_SUBTITLE, IDC_HEADER_ICON}) {
        ShowWindow(GetDlgItem(w.frame, id), info.full() ? SW_HIDE : SW_SHOW);
    }
    const Msg next = page == Finish ? Msg::Finish : uninstall ? Msg::Uninstall
                   : page == Components || page == Progress ? Msg::Install : Msg::Next;
    SetText(w.frame, IDOK, Tr(next));
    ShowWindow(GetDlgItem(w.frame, IDC_BACK), w.uninstaller && page == Remove ? SW_HIDE : SW_SHOW);
    ShowWindow(w.pages[page], SW_SHOW);
    InvalidateRect(w.frame, nullptr, TRUE);
    Refresh();
    if (page == Folder && !IsWindowEnabled(GetDlgItem(w.frame, IDOK))) {
        SetFocus(GetDlgItem(w.pages[page], IDC_FOLDER));
    } else if (IsWindowEnabled(GetDlgItem(w.frame, IDOK))) {
        SendMessageW(w.frame, WM_NEXTDLGCTL, reinterpret_cast<WPARAM>(GetDlgItem(w.frame, IDOK)), TRUE);
    }
}

void GoTo(Page page) {
    gWizard->history.push_back(gWizard->page);
    ShowPage(page);
}

void StartWork(bool removing) {
    auto& w = *gWizard;
    if (IsGameRunning()) {
        MessageBoxW(w.frame, Tr(Msg::GameRunning), Tr(w.uninstaller ? Msg::RemoveAppTitle : Msg::AppTitle), MB_OK | MB_ICONWARNING);
        return;
    }
    InstallOptions options;
    options.mod = Checked(w.pages[Components], IDC_MOD);
    options.maps = Checked(w.pages[Components], IDC_MAPS);
    w.removing = removing;
    SendDlgItemMessageW(w.pages[Progress], IDC_LOG, LB_RESETCONTENT, 0, 0);
    SendDlgItemMessageW(w.pages[Progress], IDC_PROGRESS, PBM_SETPOS, 0, 0);
    SetText(w.pages[Progress], IDC_STATUS, L"");
    GoTo(Progress);
    std::thread([frame = w.frame, dir = w.gameDir, options, removing] {
        const ProgressCallback report = [frame](int percent, const std::wstring& text, bool logged) {
            auto step = std::make_unique<Step>(Step{percent, text, logged});
            if (PostMessageW(frame, kMsgProgress, 0, reinterpret_cast<LPARAM>(step.get()))) step.release();
        };
        auto result = std::make_unique<ActionResult>(removing ? RunRemove(dir, report) : RunInstall(dir, options, report));
        if (PostMessageW(frame, kMsgFinished, 0, reinterpret_cast<LPARAM>(result.get()))) result.release();
    }).detach();
}

void ShowResult(ActionResult result) {
    auto& w = *gWizard;
    w.result = std::move(result);
    const HWND page = w.pages[Finish];
    std::wstring title, body;
    if (!w.result.ok) {
        title = Tr(Msg::FailedTitle);
        body = Tr(Msg::FailedBody, {w.result.error});
    } else if (w.removing) {
        title = Tr(Msg::RemovedTitle);
        body = Tr(Msg::RemovedBody);
    } else {
        title = Tr(Msg::FinishTitle);
        body = Tr(Msg::FinishBody, {VersionText()});
    }
    SetText(page, IDC_TITLE, title);
    SetText(page, IDC_BODY, body);
    const bool offerLaunch = w.result.ok && !w.removing;
    ShowWindow(GetDlgItem(page, IDC_LAUNCH), offerLaunch ? SW_SHOW : SW_HIDE);
    CheckDlgButton(page, IDC_LAUNCH, BST_UNCHECKED); // starting the game is up to the player
    ShowPage(Finish); // the history still holds the page to go back to after an error
    if (GetForegroundWindow() != w.frame) FlashWindow(w.frame, TRUE);
}

void Next() {
    auto& w = *gWizard;
    const HWND page = w.pages[w.page];
    switch (w.page) {
        case Welcome: GoTo(IsModInstalled(w.gameDir) ? Maintenance : Folder); break;
        case Maintenance: GoTo(Checked(page, IDC_REMOVE) ? Remove : Folder); break;
        case Folder:
            Refresh();
            if (!IsWindowEnabled(GetDlgItem(w.frame, IDOK))) return;
            w.gameDir = std::filesystem::path(ControlText(GetDlgItem(page, IDC_FOLDER))).lexically_normal();
            GoTo(Components);
            break;
        case Components: StartWork(false); break;
        case Remove: StartWork(true); break;
        case Finish:
            if (Checked(page, IDC_LAUNCH)) ShellExecuteW(w.frame, L"open", kLaunchUrl, nullptr, nullptr, SW_SHOWNORMAL);
            EndDialog(w.frame, w.result.ok ? 0 : 1);
            break;
        default: break;
    }
}

void Back() {
    auto& w = *gWizard;
    if (w.history.empty()) return;
    const Page page = w.history.back();
    w.history.pop_back();
    ShowPage(page);
}

void Close() {
    auto& w = *gWizard;
    if (w.page == Progress) return;
    if (w.page != Finish && !w.uninstaller && w.page != Remove &&
        MessageBoxW(w.frame, Tr(Msg::ExitConfirm), Tr(Msg::AppTitle), MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) != IDYES) {
        return;
    }
    EndDialog(w.frame, w.page == Finish && w.result.ok ? 0 : 1);
}

INT_PTR WhiteBackground(HDC dc) {
    SetTextColor(dc, GetSysColor(COLOR_WINDOWTEXT));
    SetBkColor(dc, GetSysColor(COLOR_WINDOW));
    return reinterpret_cast<INT_PTR>(GetSysColorBrush(COLOR_WINDOW));
}

INT_PTR CALLBACK PageProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_INITDIALOG:
            SetWindowLongPtrW(hwnd, DWLP_USER, lParam);
            return FALSE;
        case WM_CTLCOLORDLG:
        case WM_CTLCOLORSTATIC:
            if (kPages[static_cast<std::size_t>(GetWindowLongPtrW(hwnd, DWLP_USER))].full()) {
                return WhiteBackground(reinterpret_cast<HDC>(wParam));
            }
            return FALSE;
        case WM_COMMAND:
            if (LOWORD(wParam) == IDC_BROWSE) {
                const auto chosen = BrowseForFolder(gWizard->frame, ControlText(GetDlgItem(hwnd, IDC_FOLDER)));
                if (!chosen.empty()) SetDlgItemTextW(hwnd, IDC_FOLDER, chosen.c_str());
            }
            // Texts and check marks are also set before the pages are ready.
            if (gWizard->pages[PageCount - 1] && (HIWORD(wParam) == EN_CHANGE || HIWORD(wParam) == BN_CLICKED)) Refresh();
            return TRUE;
        default: return FALSE;
    }
}

void InitFrame(HWND hwnd) {
    auto& w = *gWizard;
    w.frame = hwnd;
    const auto instance = GetModuleHandleW(nullptr);
    for (const auto& [kind, metric] : {std::pair{ICON_BIG, SM_CXICON}, std::pair{ICON_SMALL, SM_CXSMICON}}) {
        const int size = GetSystemMetrics(metric);
        SendMessageW(hwnd, WM_SETICON, static_cast<WPARAM>(kind),
                     reinterpret_cast<LPARAM>(LoadImageW(instance, MAKEINTRESOURCEW(IDI_APP), IMAGE_ICON, size, size, LR_SHARED)));
    }
    SetWindowTextW(hwnd, Tr(w.uninstaller ? Msg::RemoveAppTitle : Msg::AppTitle));
    SetText(hwnd, IDC_BACK, Tr(Msg::Back));
    SetText(hwnd, IDCANCEL, Tr(Msg::Cancel));
    w.boldFont = MakeFont(hwnd, 9, FW_BOLD);
    w.titleFont = MakeFont(hwnd, 13, FW_SEMIBOLD);
    SendDlgItemMessageW(hwnd, IDC_TITLE, WM_SETFONT, reinterpret_cast<WPARAM>(w.boldFont), FALSE);

    for (int index = 0; index < PageCount; ++index) {
        const HWND page = CreateDialogParamW(instance, MAKEINTRESOURCEW(kPages[index].dialog), hwnd, PageProc, index);
        RECT origin{0, kPages[index].full() ? 0 : 33, 0, 0};
        MapDialogRect(hwnd, &origin);
        // First in the tab order, before the wizard's own buttons.
        SetWindowPos(page, HWND_TOP, 0, origin.top, 0, 0, SWP_NOSIZE | SWP_NOACTIVATE);
        w.pages[index] = page;
        if (kPages[index].full()) {
            SendDlgItemMessageW(page, IDC_TITLE, WM_SETFONT, reinterpret_cast<WPARAM>(w.titleFont), FALSE);
            const HWND picture = GetDlgItem(page, IDC_BANNER);
            if (!w.banner) w.banner = MakeBanner(picture);
            SendMessageW(picture, STM_SETIMAGE, IMAGE_BITMAP, reinterpret_cast<LPARAM>(w.banner));
        }
    }
    for (const auto& label : kLabels) SetText(w.pages[label.page], label.control, Tr(label.text));
    SetText(w.pages[Welcome], IDC_BODY, Tr(Msg::WelcomeBody, {VersionText()}));
    for (const int id : kComponents) CheckDlgButton(w.pages[Components], id, BST_CHECKED);
    CheckDlgButton(w.pages[Maintenance], IDC_UPDATE, BST_CHECKED);
    for (const Page page : {Folder, Remove}) SetText(w.pages[page], IDC_FOLDER, w.gameDir.wstring());
    SendDlgItemMessageW(w.pages[Progress], IDC_PROGRESS, PBM_SETRANGE32, 0, 100);

    SetTimer(hwnd, kCheckTimer, 1000, nullptr); // notices when the game closes
    ShowPage(w.uninstaller ? Remove : Welcome);
}

INT_PTR CALLBACK FrameProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto& w = *gWizard;
    switch (msg) {
        case WM_INITDIALOG:
            InitFrame(hwnd);
            return FALSE; // ShowPage set the focus
        case WM_ERASEBKGND: {
            const auto dc = reinterpret_cast<HDC>(wParam);
            RECT area{}, header{0, 0, 1, 32}, footer{0, 167, 1, 168};
            GetClientRect(hwnd, &area);
            FillRect(dc, &area, GetSysColorBrush(COLOR_BTNFACE));
            MapDialogRect(hwnd, &header);
            MapDialogRect(hwnd, &footer);
            header.right = footer.right = area.right;
            if (!kPages[w.page].full()) {
                FillRect(dc, &header, GetSysColorBrush(COLOR_WINDOW));
                DrawEdge(dc, &header, EDGE_ETCHED, BF_BOTTOM);
            }
            DrawEdge(dc, &footer, EDGE_ETCHED, BF_TOP);
            SetWindowLongPtrW(hwnd, DWLP_MSGRESULT, TRUE);
            return TRUE;
        }
        case WM_CTLCOLORSTATIC: return WhiteBackground(reinterpret_cast<HDC>(wParam));
        case WM_TIMER:
            if (w.page == Folder) Refresh();
            return TRUE;
        case WM_CLOSE: Close(); return TRUE;
        case WM_COMMAND:
            switch (LOWORD(wParam)) {
                case IDOK:
                    if (IsWindowEnabled(GetDlgItem(hwnd, IDOK))) Next();
                    return TRUE;
                case IDC_BACK: Back(); return TRUE;
                case IDCANCEL: Close(); return TRUE;
                default: return FALSE;
            }
        case kMsgProgress: {
            const std::unique_ptr<Step> step(reinterpret_cast<Step*>(lParam));
            const HWND page = w.pages[Progress];
            SetText(page, IDC_STATUS, step->text);
            SendDlgItemMessageW(page, IDC_PROGRESS, PBM_SETPOS, static_cast<WPARAM>(step->percent), 0);
            if (step->logged) {
                const auto row = SendDlgItemMessageW(page, IDC_LOG, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(step->text.c_str()));
                SendDlgItemMessageW(page, IDC_LOG, LB_SETTOPINDEX, static_cast<WPARAM>(row), 0);
            }
            return TRUE;
        }
        case kMsgFinished: {
            const std::unique_ptr<ActionResult> result(reinterpret_cast<ActionResult*>(lParam));
            ShowResult(std::move(*result));
            return TRUE;
        }
        case WM_DESTROY:
            KillTimer(hwnd, kCheckTimer);
            for (const HGDIOBJ object : {HGDIOBJ(w.boldFont), HGDIOBJ(w.titleFont), HGDIOBJ(w.banner)}) DeleteObject(object);
            return FALSE;
        default: return FALSE;
    }
}

void TranslateLanguageDialog(HWND hwnd) {
    SetWindowTextW(hwnd, Tr(Msg::LanguageTitle));
    SetText(hwnd, IDC_BODY, Tr(Msg::LanguagePrompt));
    SetText(hwnd, IDOK, Tr(Msg::Ok));
    SetText(hwnd, IDCANCEL, Tr(Msg::Cancel));
}

INT_PTR CALLBACK LanguageProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM) {
    if (msg == WM_INITDIALOG) {
        SendMessageW(hwnd, WM_SETICON, ICON_BIG,
                     reinterpret_cast<LPARAM>(LoadIconW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(IDI_APP))));
        for (const auto& language : kLanguages) {
            SendDlgItemMessageW(hwnd, IDC_LANGUAGE, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(language.name));
        }
        SendDlgItemMessageW(hwnd, IDC_LANGUAGE, CB_SETCURSEL, static_cast<WPARAM>(gLanguage), 0);
        TranslateLanguageDialog(hwnd);
        SetFocus(GetDlgItem(hwnd, IDC_LANGUAGE));
        return FALSE;
    }
    if (msg != WM_COMMAND) return FALSE;
    switch (LOWORD(wParam)) {
        case IDC_LANGUAGE:
            if (HIWORD(wParam) == CBN_SELCHANGE) {
                const auto index = SendDlgItemMessageW(hwnd, IDC_LANGUAGE, CB_GETCURSEL, 0, 0);
                if (index >= 0 && index < static_cast<LRESULT>(kLanguages.size())) gLanguage = kLanguages[static_cast<std::size_t>(index)].id;
                TranslateLanguageDialog(hwnd);
            }
            return TRUE;
        case IDOK:
        case IDCANCEL: EndDialog(hwnd, LOWORD(wParam)); return TRUE;
        default: return FALSE;
    }
}

// A program cannot delete its own file, so the uninstaller works from a copy in the temporary folder.
bool ContinueFromTemp(const std::filesystem::path& self) {
    std::error_code ec;
    const auto temp = std::filesystem::temp_directory_path(ec) / kUninstallerName;
    if (ec || !CopyFileW(self.c_str(), temp.c_str(), FALSE)) return false;
    const std::wstring arguments = L"--uninstall \"" + self.parent_path().wstring() + L"\" --lang " + CurrentLanguage().code;
    return reinterpret_cast<INT_PTR>(ShellExecuteW(nullptr, L"open", temp.c_str(), arguments.c_str(), nullptr, SW_SHOWNORMAL)) > 32;
}

std::filesystem::path OwnPath() {
    std::wstring path(32768, L'\0');
    path.resize(GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size())));
    return path;
}

struct Arguments {
    std::wstring command;
    std::filesystem::path folder;
    std::wstring language;
};

Arguments ParseArguments() {
    Arguments out;
    int count = 0;
    LPWSTR* list = CommandLineToArgvW(GetCommandLineW(), &count);
    for (int i = 1; list && i < count; ++i) {
        const std::wstring item = list[i];
        if (item == L"--lang" && i + 1 < count) out.language = list[++i];
        else if (item.starts_with(L"--")) out.command = item;
        else out.folder = item;
    }
    LocalFree(list);
    return out;
}

// --install <folder>, --remove <folder> and --detect run without windows.
int RunCommand(const Arguments& arguments) {
    if (GetFileType(GetStdHandle(STD_OUTPUT_HANDLE)) == FILE_TYPE_UNKNOWN && AttachConsole(ATTACH_PARENT_PROCESS)) {
        FILE* console = nullptr;
        freopen_s(&console, "CONOUT$", "w", stdout);
    }
    _setmode(_fileno(stdout), _O_U8TEXT);
    if (arguments.command == L"--detect") {
        const auto folder = DetectSteamGameDir();
        std::fwprintf(stdout, L"%ls\n", folder.c_str());
        return folder.empty() ? 1 : 0;
    }
    const ProgressCallback report = [](int percent, const std::wstring& text, bool logged) {
        if (!logged) return;
        std::fwprintf(stdout, L"[%3d%%] %ls\n", percent, text.c_str());
        std::fflush(stdout);
    };
    InstallOptions options;
    const auto result = arguments.command == L"--install" ? RunInstall(arguments.folder, options, report)
                                                          : RunRemove(arguments.folder, report);
    if (!result.ok) std::fwprintf(stdout, L"%ls\n", result.error.c_str());
    return result.ok ? 0 : 1;
}

void ChooseDefaultLanguage(const Arguments& arguments, const Registration& last) {
    if (SetLanguage(arguments.language) || SetLanguage(last.language)) return;
    wchar_t system[LOCALE_NAME_MAX_LENGTH]{};
    if (LCIDToLocaleName(MAKELCID(GetUserDefaultUILanguage(), SORT_DEFAULT), system, LOCALE_NAME_MAX_LENGTH, 0)) SetLanguage(system);
}

int RunWizard(const Arguments& arguments, const Registration& last) {
    Wizard wizard;
    gWizard = &wizard;
    wizard.uninstaller = !HasPayload();
    const auto self = OwnPath();
    if (wizard.uninstaller) {
        if (arguments.command != L"--uninstall") {
            if (IsModInstalled(self.parent_path()) && ContinueFromTemp(self)) return 0;
            wizard.gameDir = self.parent_path();
        } else {
            wizard.gameDir = arguments.folder;
        }
    } else {
        const auto instance = GetModuleHandleW(nullptr);
        if (arguments.language.empty() &&
            DialogBoxParamW(instance, MAKEINTRESOURCEW(IDD_LANGUAGE), nullptr, LanguageProc, 0) != IDOK) return 1;
        wizard.gameDir = !arguments.folder.empty() ? arguments.folder
                       : IsModInstalled(last.gameDir) ? last.gameDir : DetectSteamGameDir();
    }
    const auto result = DialogBoxParamW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(IDD_FRAME), nullptr, FrameProc, 0);
    return static_cast<int>(result);
}

} // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    const auto arguments = ParseArguments();
    const auto last = ReadRegistration();
    ChooseDefaultLanguage(arguments, last);
    if (arguments.command == L"--install" || arguments.command == L"--remove" || arguments.command == L"--detect") {
        return RunCommand(arguments);
    }
    if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE))) return 1;
    INITCOMMONCONTROLSEX controls{sizeof(controls), ICC_PROGRESS_CLASS | ICC_STANDARD_CLASSES};
    InitCommonControlsEx(&controls);
    const int result = RunWizard(arguments, last);
    CoUninitialize();
    return result;
}
