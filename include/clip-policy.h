#pragma once

#include <stdbool.h>
#include <stdlib.h>

static inline bool clipUseRfcommPolicy(void)
{
	const char *args = getenv("WAYNERGY_RFCOMM_ARGS");
	return args && *args;
}
