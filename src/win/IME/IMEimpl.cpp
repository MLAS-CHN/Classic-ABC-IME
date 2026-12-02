// IME.cpp : Defines the exported functions for the DLL application.
//

#include "stdafx.h"
#include <algorithm>
#include "IME.h"
#include "../util.h"
#include "../settings.h"

HINSTANCE IME::s_hModule = 0;
HIMCMap IME::s_instances;

IME::IME(HIMC hIMC)
    : m_hIMC(hIMC) {
}

HINSTANCE IME::GetModuleInstance() {
  return s_hModule;
}

void IME::SetModuleInstance(HINSTANCE hModule) {
  s_hModule = hModule;
}

HRESULT IME::RegisterUIClass() {
  WNDCLASSEX wc;
  wc.cbSize = sizeof(WNDCLASSEX);
  wc.style = CS_IME;
  wc.lpfnWndProc = IME::UIWndProc;
  wc.cbClsExtra = 0;
  wc.cbWndExtra = 2 * sizeof(LONG);
  wc.hInstance = GetModuleInstance();
  wc.hCursor = NULL;
  wc.hIcon = NULL;
  wc.lpszMenuName = NULL;
  wc.lpszClassName = GetUIClassName();
  wc.hbrBackground = NULL;
  wc.hIconSm = NULL;

  if (RegisterClassExW(&wc) == 0) {
    DWORD dwErr = GetLastError();
    return HRESULT_FROM_WIN32(dwErr);
  }

  return S_OK;
}

HRESULT IME::UnregisterUIClass() {
  if (!UnregisterClassW(GetUIClassName(), GetModuleInstance())) {
    DWORD dwErr = GetLastError();
    return HRESULT_FROM_WIN32(dwErr);
  }
  return S_OK;
}

LPCWSTR IME::GetUIClassName() {
  return L"TSFClass";
}

LRESULT WINAPI IME::UIWndProc(HWND hWnd,
                                    UINT uMsg,
                                    WPARAM wp,
                                    LPARAM lp) {
  HIMC hIMC = (HIMC)GetWindowLongPtr(hWnd, 0);
  if (hIMC) {
    std::shared_ptr<IME> p = IME::GetInstance(hIMC);
    if (!p)
      return 0;
    return p->OnUIMessage(hWnd, uMsg, wp, lp);
  } else {
    if (!IsIMEMessage(uMsg)) {
      return DefWindowProcW(hWnd, uMsg, wp, lp);
    }
  }

  return 0;
}

BOOL IME::IsIMEMessage(UINT uMsg) {
  switch (uMsg) {
    case WM_IME_STARTCOMPOSITION:
    case WM_IME_ENDCOMPOSITION:
    case WM_IME_COMPOSITION:
    case WM_IME_NOTIFY:
    case WM_IME_SETCONTEXT:
    case WM_IME_CONTROL:
    case WM_IME_COMPOSITIONFULL:
    case WM_IME_SELECT:
    case WM_IME_CHAR:
      return TRUE;
    default:
      return FALSE;
  }

  return FALSE;
}

std::shared_ptr<IME> IME::GetInstance(HIMC hIMC, bool create) {
  if (!s_instances.is_valid()) {
    return std::shared_ptr<IME>();
  }
  std::lock_guard<std::mutex> lock(s_instances.get_mutex());
  if (!hIMC || (!create && !s_instances.count(hIMC))) return {};
  std::shared_ptr<IME>& p = s_instances[hIMC];
  if (!p) {
    p.reset(new IME(hIMC));
  }
  return p;
}

void IME::ForgetInstance(HIMC hIMC) {
  std::lock_guard<std::mutex> lock(s_instances.get_mutex());
  s_instances.erase(hIMC);
}

void IME::Cleanup() {
  std::map<HIMC, std::shared_ptr<IME>> instances;
  {
    std::lock_guard<std::mutex> lock(s_instances.get_mutex());
    s_instances.swap(instances);
  }
  for (const auto& entry : instances)
    entry.second->_ShutdownEngine();
}

LRESULT IME::OnIMESelect(BOOL fSelect) {
  ImmSetOpenStatus(m_hIMC, fSelect);
  if (fSelect) {
    return _Initialize();
  } else {
    return _Finalize();
  }
}

static bool has_foreground_keyboard_focus() {
  GUITHREADINFO gui = {sizeof(gui)};
  return GetGUIThreadInfo(0, &gui) && gui.hwndFocus &&
         GetWindowThreadProcessId(gui.hwndFocus, nullptr) == GetCurrentThreadId();
}

LRESULT IME::OnIMEFocus(BOOL fFocus) {
  if (!fFocus) {
    if (_engineReady) ClassicABC::SetFocused(false);
    return 0;
  }
  LPINPUTCONTEXT lpIMC = ImmLockIMC(m_hIMC);
  if (!lpIMC) {
    return 0;
  }
  if (!(lpIMC->fdwInit & INIT_COMPFORM)) {
    lpIMC->cfCompForm.dwStyle = CFS_DEFAULT;
    GetCursorPos(&lpIMC->cfCompForm.ptCurrentPos);
    ScreenToClient(lpIMC->hWnd, &lpIMC->cfCompForm.ptCurrentPos);
    lpIMC->fdwInit |= INIT_COMPFORM;
  }
  ImmUnlockIMC(m_hIMC);
  if (_engineReady && has_foreground_keyboard_focus())
    ClassicABC::SetFocused(true);

  return 0;
}

LRESULT IME::OnUIMessage(HWND hWnd, UINT uMsg, WPARAM wp, LPARAM lp) {
  LPINPUTCONTEXT lpIMC = (LPINPUTCONTEXT)ImmLockIMC(m_hIMC);
  if (!IsIMEMessage(uMsg)) {
    ImmUnlockIMC(m_hIMC);
    return DefWindowProcW(hWnd, uMsg, wp, lp);
  }
  ImmUnlockIMC(m_hIMC);
  return 0;
}

LRESULT IME::_OnIMENotify(LPINPUTCONTEXT lpIMC, WPARAM wp, LPARAM lp) {
  return 0;
}

BOOL IME::ProcessKeyEvent(UINT vKey,
                                KeyInfo kinfo,
                                const LPBYTE lpbKeyState) {
  if (!ImmGetOpenStatus(m_hIMC))
    return FALSE;
  if (!_engineReady)
    return FALSE;

  if (kinfo.isKeyUp)
    return ClassicABC::OnKeyUp(vKey);
  // IMM can deliver the first key before the context's focus notification.
  if (!ClassicABC::IsActive()) ClassicABC::SetFocused(true);
  if (!ClassicABC::TestKeyDown(vKey))
    return FALSE;
  return ClassicABC::OnKeyDown(vKey);
}

void IME::_InitEngine() {
  if (_engineReady) return;

  wchar_t dllDir[MAX_PATH] = {0};
  GetModuleFileNameW(s_hModule, dllDir, MAX_PATH);
  wchar_t* p = wcsrchr(dllDir, L'\\');
  if (p) *p = L'\0';
  _dllDir = dllDir;

  if (GetFileAttributesW((_dllDir + L"\\data").c_str()) == INVALID_FILE_ATTRIBUTES) {
    wchar_t pDataDir[MAX_PATH] = {0};
    DWORD len = GetEnvironmentVariableW(L"ProgramData", pDataDir, MAX_PATH);
    if (len > 0) {
      std::wstring fallback = std::wstring(pDataDir) + L"\\ClassicABC";
      if (GetFileAttributesW((fallback + L"\\data").c_str()) != INVALID_FILE_ATTRIBUTES)
        _dllDir = fallback;
    }
  }

  {
    int n = WideCharToMultiByte(CP_UTF8, 0, dllDir, -1, nullptr, 0, nullptr, nullptr);
    if (n > 0) {
      std::string dir((size_t)(n - 1), '\0');
      WideCharToMultiByte(CP_UTF8, 0, dllDir, -1, &dir[0], n, nullptr, nullptr);
      load_settings(dir);      // 先读配置：日志开关在 init_logger 前生效
      init_logger_with_dir(dir);
    }
  }

  std::wstring dataPath = _dllDir + L"\\data";
  if (!ClassicABC::ConfigureDataDir(dataPath)) {
    MessageBoxW(NULL, (L"无法读取拼音映射、单字词频或用户词库。\n词库目录: " + dataPath).c_str(),
                L"经典ABC - 错误", MB_OK | MB_ICONERROR);
    return;
  }

  ClassicABC::Initialize(s_hModule);

  if (ClassicABC::LoadBuiltinSkin(ClassicABC::BuiltinSkinId::Candidate, _skin))
    ClassicABC::SetSkin(&_skin);
  if (ClassicABC::LoadBuiltinSkin(ClassicABC::BuiltinSkinId::Settings, _settingsSkin))
    ClassicABC::SetSettingsSkin(&_settingsSkin);
  if (ClassicABC::LoadBuiltinSkin(ClassicABC::BuiltinSkinId::Button, _btnSkin))
    ClassicABC::SetBtnSkin(&_btnSkin);

  ClassicABC::SetBtnIcon(0, (_dllDir + L"\\res\\ABC_ICON.png").c_str());
  ClassicABC::SetBtnIcon(2, (_dllDir + L"\\res\\half.png").c_str());
  ClassicABC::SetBtnIcon(3, (_dllDir + L"\\res\\sign.png").c_str());
  ClassicABC::SetBtnIcon(4, (_dllDir + L"\\res\\keyboard.png").c_str());
  ClassicABC::SetModeIcon(0, (_dllDir + L"\\res\\capital.png").c_str());
  ClassicABC::SetModeIcon(1, (_dllDir + L"\\res\\english.png").c_str());
  ClassicABC::SetModeIcon(2, (_dllDir + L"\\res\\pinyin.png").c_str());
  ClassicABC::SetLockIcon((_dllDir + L"\\res\\ABC_ICON_GRAY.png").c_str());
  ClassicABC::SetSignEnIcon((_dllDir + L"\\res\\sign_en.png").c_str());

  _engineReady = true;
  if (has_foreground_keyboard_focus()) ClassicABC::SetFocused(true);
}

void IME::_ShutdownEngine() {
  if (!_engineReady) return;
  ClassicABC::SetActive(false);
  ClassicABC::SetSkin(nullptr);
  ClassicABC::FreeSkin(_skin);
  ClassicABC::SetSettingsSkin(nullptr);
  ClassicABC::FreeSkin(_settingsSkin);
  ClassicABC::SetBtnSkin(nullptr);
  ClassicABC::FreeSkin(_btnSkin);
  ClassicABC::Shutdown();
  _engineReady = false;
}

HRESULT IME::_Initialize() {
  LPINPUTCONTEXT lpIMC = ImmLockIMC(m_hIMC);
  if (!lpIMC)
    return E_FAIL;

  lpIMC->fOpen = TRUE;

  HIMCC& hIMCC = lpIMC->hCompStr;
  if (!hIMCC)
    hIMCC = ImmCreateIMCC(sizeof(CompositionInfo));
  else
    hIMCC = ImmReSizeIMCC(hIMCC, sizeof(CompositionInfo));
  if (!hIMCC) {
    ImmUnlockIMC(m_hIMC);
    return E_FAIL;
  }

  CompositionInfo* pInfo = (CompositionInfo*)ImmLockIMCC(hIMCC);
  if (!pInfo) {
    ImmUnlockIMC(m_hIMC);
    return E_FAIL;
  }

  pInfo->Reset();
  ImmUnlockIMCC(hIMCC);
  ImmUnlockIMC(m_hIMC);

  _InitEngine();

  return S_OK;
}

HRESULT IME::_Finalize() {
  _ShutdownEngine();

  LPINPUTCONTEXT lpIMC = ImmLockIMC(m_hIMC);
  if (lpIMC) {
    lpIMC->fOpen = FALSE;
    if (lpIMC->hCompStr) {
      ImmDestroyIMCC(lpIMC->hCompStr);
      lpIMC->hCompStr = NULL;
    }
    ImmUnlockIMC(m_hIMC);
  }

  return S_OK;
}
