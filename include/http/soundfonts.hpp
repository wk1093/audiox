#pragma once

#include "http/context.hpp"

int handleSoundFontRequest(HttpServer *server, int cfd, const char *method,
                          const char *path, const char *query, int upload = -1);
