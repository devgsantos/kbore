#pragma once

#include <string>

namespace nstv {

// Interface languages. English text is the key: tr("Settings") returns the translation for the
// active language, or the English text itself when there is none.
//
// Codes stored in config.json: "pt-BR", "en-US", "es-ES". An empty value means "follow the
// console language" (resolved at startup by resolveUiLanguage).
std::string normalizeUiLanguage(const std::string &code);
std::string resolveUiLanguage(const std::string &configured);
void setUiLanguage(const std::string &code);
std::string uiLanguage();
std::string uiLanguageLabel(const std::string &code);
std::string nextUiLanguage(const std::string &code, int direction);

const char *tr(const char *english);
std::string tr(const std::string &english);

} // namespace nstv
