#pragma once

#include "gl.hpp"
#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>
#include <string_view>

namespace wyvern::turbo {

enum class Filter { Linear, Gsr, Asr };
Filter filterFor(std::string_view vendor, std::string_view renderer);
bool hasExtension(std::string_view list, std::string_view name);
bool error(const char *feature);
void initWorld(const Config &cfg, Filter filter, bool qcom);
void startWorld(const rd::Frame *frame);
void finishWorld();
void freeWorld(bool current);
void viewport(int x, int y, int width, int height, const rd::View *view);
void beforeBind(GLenum target);

}  // namespace wyvern::turbo
