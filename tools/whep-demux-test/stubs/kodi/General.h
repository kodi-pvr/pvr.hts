// Host test stub of kodi/General.h
#pragma once
#include <string>
#define LANG_FMT_ISO_639_2 1
namespace kodi
{
inline std::string GetLanguage(int, bool)
{
  return "deu";
}
} // namespace kodi
