#pragma once

#include <windows.h>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace shop {
// The client may switch code pages during language initialization. Round-trip
// each string before handing its bytes to the native font and tooltip routines.
inline std::string encode(const char* source, unsigned page) {
  int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, source, -1, nullptr, 0);
  if (n <= 1 || n > 256) return {};
  std::wstring wide(n, 0);
  if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, source, -1, wide.data(), n)) return {};
  for (int i = 0; i < n - 1; ++i) if (wide[i] < 32) return {};
  int bytes = WideCharToMultiByte(page, 0, wide.data(), n, nullptr, 0, nullptr, nullptr);
  if (bytes <= 1 || bytes > 256) return {};
  std::string result(bytes, 0);
  if (!WideCharToMultiByte(page, 0, wide.data(), n, result.data(), bytes, nullptr, nullptr)) return {};
  std::wstring check(n, 0);
  if (MultiByteToWideChar(page, 0, result.data(), bytes, check.data(), n) != n || wide != check) return {};
  result.pop_back();
  return result;
}

// CBitmapRes::DecodeBitmap trusts the header and ignores the length parameter.
// Check the whole RGB block first, including the offset supported by the decoder.
inline bool readBmp(const wchar_t* path, std::vector<unsigned char>& bytes) {
  constexpr int size = 54 + 56 * 31 * 3;
  FILE* file = nullptr;
  if (_wfopen_s(&file, path, L"rb") || !file) return false;
  // The original winter skin appends two bytes to align the file to 4 bytes.
  bytes.resize(size + 2);
  auto length = std::fread(bytes.data(), 1, bytes.size(), file);
  bool full = (length == size || length == size + 2) && std::fgetc(file) == EOF && !std::ferror(file);
  std::fclose(file);
  if (!full) return false;
  bytes.resize(length);
  BITMAPFILEHEADER header;
  BITMAPINFOHEADER info;
  std::memcpy(&header, bytes.data(), sizeof(header));
  std::memcpy(&info, bytes.data() + sizeof(header), sizeof(info));
  return header.bfType == 0x4d42 && header.bfSize == length && header.bfOffBits == 54 &&
         info.biSize == 40 && info.biWidth == 56 && info.biHeight == 31 && info.biPlanes == 1 &&
         info.biBitCount == 24 && info.biCompression == BI_RGB &&
         (!info.biSizeImage || info.biSizeImage == size - 54 || info.biSizeImage == length - 54);
}
} // namespace shop
