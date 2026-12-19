#pragma once

#include "Input.h"

#include "Network/TextEncoding.h"
#include "Resource/Bitmap/BitmapResource.h"
#include "Resource/Bitmap/TextureNames.h"
#include "Resource/ResourceMgr.h"
#include "UI/Buttons/UIBmpRadioBtn.h"

namespace shop {

struct TabImage {
  const wchar_t* path = L"";
  std::unique_ptr<CBitmapRes> bitmap;

  bool load() {
    if (!*path || bitmap) return true;
    std::vector<unsigned char> bytes;
    if (!readBmp(path, bytes)) return false;
    auto decoded = std::make_unique<CBitmapRes>();
    if (!decoded->DecodeBitmap(bytes.data(), static_cast<int>(bytes.size()), false)) {
      decoded->Unload();
      return false;
    }
    bitmap = std::move(decoded);
    return true;
  }

  ~TabImage() {
    if (bitmap) bitmap->image.Clear();
  }
};

struct Tab {
  const char* name = "";
  const char* tooltip = "";
  TabImage images[3];

  CBitmapRes* image(UIBmpRadioBtn& button, bool scaled) {
    int index = button.m_disabled ? 2 : button.geometry.state == 1 ? 1 : 0;
    if (images[index].bitmap) return images[index].bitmap.get();
    if (!scaled) return nullptr;
    auto& original = index == 2 ? button.m_disabledName : index == 1 ? button.m_pressedName :
                     button.m_hovered ? button.m_hoverName : button.m_normalName;
    return static_cast<CBitmapRes*>(ResourceMgr::Instance().Load(Resolve(original.c_str())));
  }
};
} // namespace shop
