// miniaudio, with only what Desk uses. audio.cpp holds the implementation.
#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define MA_NO_ENCODING
#define MA_NO_DECODING
#define MA_NO_GENERATION
#define MA_NO_RESOURCE_MANAGER
#define MA_NO_NODE_GRAPH
#define MA_NO_ENGINE
#define MA_ENABLE_ONLY_SPECIFIC_BACKENDS
#define MA_ENABLE_WASAPI
#ifdef __clang__
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Weverything"
#endif
#include "miniaudio.h"
#ifdef __clang__
#pragma clang diagnostic pop
#endif
