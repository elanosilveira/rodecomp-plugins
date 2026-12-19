#pragma once
#include <windows.h>
#include <string>

class CGameMode;
namespace gamecontrol {
  void OpenExplorer(HWND owner, const std::string& extension);
  void UpdateExplorer(CGameMode* game);
  void CloseExplorer();
  void ShowExtensionView(const std::string& extension, const std::string& page, CGameMode& game);
  std::string ViewState(const std::string& extension);
}
