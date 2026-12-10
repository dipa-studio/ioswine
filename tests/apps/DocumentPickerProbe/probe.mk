# From the repo root: make -f Makefile -f tests/apps/DocumentPickerProbe/probe.mk documentpickerprobe-app
doc_probe_src := tests/apps/DocumentPickerProbe
doc_probe_app := build/tests/apps/DocumentPickerProbe.app

.PHONY: documentpickerprobe-app documentpickerprobe-pc
documentpickerprobe-app: $(doc_probe_app)/DocumentPickerProbe $(doc_probe_app)/Info.plist

documentpickerprobe-pc: lsk hostpresent documentpickerprobe-app build/document-picker/branch-trace.so
	python3 -B $(doc_probe_src)/replay.py

$(doc_probe_app)/Info.plist: $(doc_probe_src)/Info.plist
	@mkdir -p $(@D)
	cp $< $@

$(doc_probe_app)/DocumentPickerProbe: $(doc_probe_src)/main.m tests/apps/TapLamp/UIKitAPI.h \
        $(doc_probe_src)/UIKit.tbd $(doc_probe_src)/UniformTypeIdentifiers.tbd tests/apps/NetProbe/Foundation.tbd \
        tests/apps/TapLamp/libobjc.tbd tests/apps/TapLamp/CoreFoundation.tbd tests/libsys/libSystem.tbd
	@mkdir -p $(@D)
	$(HOST_CLANG) $(MACHO_CFLAGS) -fobjc-arc -Wall -Wextra -Werror -c $< -o build/tests/apps/DocumentPickerProbe.o
	$(LD64) $(LD64_FLAGS) -o $@ build/tests/apps/DocumentPickerProbe.o $(filter %.tbd,$^)

build/document-picker/branch-trace.so: $(doc_probe_src)/branch_trace.c
	@mkdir -p $(@D)
	$(CC) $(CPPFLAGS) -std=gnu11 -O2 -Wall -Wextra -Werror -shared -fPIC -fvisibility=hidden $< -o $@ $$(pkg-config --cflags --libs glib-2.0)
