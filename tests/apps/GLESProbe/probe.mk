# Included by the root Makefile.
gles_probe_src := tests/apps/GLESProbe
gles_probe_bin := build/tests/apps/GLESProbe

.PHONY: gles-probe
gles-probe: $(gles_probe_bin)

$(gles_probe_bin): $(gles_probe_src)/main.m \
                   $(gles_probe_src)/OpenGLES.tbd \
                   $(gles_probe_src)/QuartzCore.tbd \
                   $(gles_probe_src)/IOSurface.tbd \
                   guest/pasteboard/stubs/libobjc.tbd \
                   tests/libsys/libSystem.tbd
	@mkdir -p $(@D)
	$(HOST_CLANG) $(MACHO_CFLAGS) -fobjc-arc -Wall -Wextra -Werror -c $< -o $@.o
	$(LD64) $(LD64_FLAGS) -o $@ $@.o $(filter %.tbd,$^)
