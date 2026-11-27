#pragma once

#include <stdbool.h>
#include <stddef.h>

bool clipIsPng(const unsigned char *data, size_t size);
unsigned char *clipPngToDib(const unsigned char *data, size_t size, size_t *out_size);
unsigned char *clipDibToPng(const unsigned char *data, size_t size, size_t *out_size);
