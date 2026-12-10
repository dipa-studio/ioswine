#pragma once
#include <stdbool.h>
bool ATrace_isEnabled(void);
void ATrace_beginSection(const char *name);
void ATrace_endSection(void);
