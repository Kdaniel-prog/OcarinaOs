# ── Voice service (docs/desktop/voice.md) ─────────────────────────────────────────────
# eSpeak NG is a release download checked by sha256 (tools/fetch_release.sh), built here without CMake into its unmodified
# command-line program: it compiles the phoneme data and the dictionaries at build time, and ocarina-voice runs it per
# utterance on the ISO. A separate program, because eSpeak NG is GPL-3.0-or-later and our code GPL-2.0-only (docs/desktop/voice.md).

ESPEAK_VERSION        := 1.52.0
ESPEAK_DIRECTORY      := third_party/espeak-ng
ESPEAK_SOURCE         := $(ESPEAK_DIRECTORY)/src/libespeak-ng/speech.c
VOICE_BUILD           := build/voice
ESPEAK_LIBRARY_NAMES  := common mnemonics error ieee80 compiledata compiledict dictionary encoding intonation langopts numbers \
                         phoneme phonemelist readclause setlengths soundicon spect ssml synthdata synthesize tr_languages translate \
                         translateword voices wavegen speech espeak_api klatt
ESPEAK_UNICODE_NAMES  := case categories ctype proplist scripts tostring
ESPEAK_OBJECTS        := $(ESPEAK_LIBRARY_NAMES:%=$(VOICE_BUILD)/espeak/%.o) $(ESPEAK_UNICODE_NAMES:%=$(VOICE_BUILD)/espeak/unicode_%.o)
ESPEAK_CONFIG         := $(VOICE_BUILD)/espeak/config.h
ESPEAK_PROGRAM        := $(VOICE_BUILD)/espeak-ng
ESPEAK_INCLUDES       := -I$(VOICE_BUILD)/espeak -I$(ESPEAK_DIRECTORY)/src/include -I$(ESPEAK_DIRECTORY)/src/include/compat \
                         -I$(ESPEAK_DIRECTORY)/src/ucd-tools/src/include
# Vendored code: upstream's own warning set is not ours, so its warnings are not counted (the service itself builds with -Wall -Wextra).
ESPEAK_CFLAGS         := -std=gnu11 -O2 -fwrapv -w -DLIBESPEAK_NG_EXPORT=1 -DPATH_ESPEAK_DATA='"/usr/share/espeak-ng-data"' $(ESPEAK_INCLUDES)

# The wizard's languages (setup_languages[] in page_language.c): dictionaries, language files and the three voices of docs/desktop/voice.md.
VOICE_DICTIONARIES    := hu en de fr es pl ro sk cs hr sl sr it nl pt da no sv fi tr el bg uk ru
VOICE_LANGUAGE_FILES  := urj/hu gmw/en gmw/en-US gmw/de roa/fr roa/es zlw/pl roa/ro zlw/sk zlw/cs zls/hr zls/sl zls/sr roa/it gmw/nl \
                         roa/pt roa/pt-BR gmq/da gmq/nb gmq/sv urj/fi trk/tr grk/el zls/bg zle/uk zle/ru
VOICE_VARIANTS        := f1 f5 m4
VOICE_DATA_STAGE      := $(VOICE_BUILD)/data
VOICE_DATA            := $(VOICE_DATA_STAGE)/espeak-ng-data
VOICE_DATA_STAMP      := $(VOICE_DATA)/phondata
# What the ISO carries, relative to espeak-ng-data: no source files, no other languages.
VOICE_DATA_FILES      := phondata phonindex phontab intonations $(VOICE_DICTIONARIES:%=%_dict) $(VOICE_LANGUAGE_FILES:%=lang/%) \
                         $(VOICE_VARIANTS:%=voices/!v/%)

VOICE_SERVICE_SOURCES := $(wildcard distribution/desktop/voice_service/*.c)
VOICE_SERVICE_OBJECTS := $(patsubst distribution/desktop/voice_service/%.c,$(VOICE_BUILD)/service/%.o,$(VOICE_SERVICE_SOURCES))
VOICE_SERVICE_ELF     := $(VOICE_BUILD)/ocarina-voice
VOICE_TREE            := $(VOICE_BUILD)/tree
VOICE_ARCHIVE         := $(VOICE_BUILD)/voice.cpio

-include $(VOICE_SERVICE_OBJECTS:.o=.d)

$(ESPEAK_SOURCE):
	bash tools/fetch_release.sh https://github.com/espeak-ng/espeak-ng/archive/refs/tags/$(ESPEAK_VERSION).tar.gz \
	    bb4338102ff3b49a81423da8a1a158b420124b055b60fa76cfb4b18677130a23 $(ESPEAK_DIRECTORY)
	touch $@

# CMake's config.h.in with the features we use: Klatt voices on; no audio library, no MBROLA, no threads, no sonic.
$(ESPEAK_CONFIG): | $(ESPEAK_SOURCE)
	@mkdir -p $(dir $@)
	printf '%s\n' '#define HAVE_MKSTEMP 1' '#define USE_ASYNC 0' '#define USE_KLATT 1' '#define USE_LIBPCAUDIO 0' '#define USE_LIBSONIC 0' \
	    '#define USE_MBROLA 0' '#define USE_SPEECHPLAYER 0' '#define PACKAGE_VERSION "$(ESPEAK_VERSION)"' > $@

$(VOICE_BUILD)/espeak/%.o: $(ESPEAK_CONFIG)
	gcc $(ESPEAK_CFLAGS) -c $(ESPEAK_DIRECTORY)/src/libespeak-ng/$*.c -o $@

$(VOICE_BUILD)/espeak/unicode_%.o: $(ESPEAK_CONFIG)
	gcc $(ESPEAK_CFLAGS) -c $(ESPEAK_DIRECTORY)/src/ucd-tools/src/$*.c -o $@

$(ESPEAK_PROGRAM): $(ESPEAK_OBJECTS)
	gcc $(ESPEAK_CFLAGS) $(ESPEAK_DIRECTORY)/src/espeak-ng.c $(ESPEAK_OBJECTS) -lm -o $@

# Upstream's data build (cmake/data.cmake), limited to the dictionaries the wizard needs; the extra word lists are left out.
$(VOICE_DATA_STAMP): $(ESPEAK_PROGRAM)
	rm -rf $(VOICE_DATA_STAGE) && mkdir -p $(VOICE_DATA)/voices $(VOICE_DATA_STAGE)/dictsource
	cp -r $(ESPEAK_DIRECTORY)/espeak-ng-data/lang $(VOICE_DATA)/
	cp -r '$(ESPEAK_DIRECTORY)/espeak-ng-data/voices/!v' $(VOICE_DATA)/voices/
	cp -r $(ESPEAK_DIRECTORY)/phsource $(VOICE_DATA_STAGE)/
	cd $(VOICE_DATA_STAGE)/phsource && ESPEAK_DATA_PATH=$(abspath $(VOICE_DATA_STAGE)) $(abspath $(ESPEAK_PROGRAM)) --compile-intonations > /dev/null 2>&1
	cd $(VOICE_DATA_STAGE)/phsource && ESPEAK_DATA_PATH=$(abspath $(VOICE_DATA_STAGE)) $(abspath $(ESPEAK_PROGRAM)) --compile-phonemes > /dev/null 2>&1
	for dictionary in $(VOICE_DICTIONARIES); do \
	    cp $(ESPEAK_DIRECTORY)/dictsource/$${dictionary}_rules $(ESPEAK_DIRECTORY)/dictsource/$${dictionary}_list $(VOICE_DATA_STAGE)/dictsource/ && \
	    for extra in listx emoji; do [ ! -f $(ESPEAK_DIRECTORY)/dictsource/$${dictionary}_$$extra ] || cp $(ESPEAK_DIRECTORY)/dictsource/$${dictionary}_$$extra $(VOICE_DATA_STAGE)/dictsource/; done && \
	    (cd $(VOICE_DATA_STAGE)/dictsource && ESPEAK_DATA_PATH=$(abspath $(VOICE_DATA_STAGE)) $(abspath $(ESPEAK_PROGRAM)) --compile=$$dictionary > /dev/null 2>&1) || exit 1; \
	done

$(VOICE_BUILD)/service/%.o: distribution/desktop/voice_service/%.c
	@mkdir -p $(VOICE_BUILD)/service
	gcc $(WAYLAND_CFLAGS) -c $< -o $@
	@echo "[CC] $<"

$(VOICE_SERVICE_ELF): $(VOICE_SERVICE_OBJECTS)
	gcc $^ -o $@
	@echo "[LD] $@"

# The service, espeak-ng, its licences and the voice data under /usr/share/espeak-ng-data: one boot module (archive:voice).
$(VOICE_ARCHIVE): $(VOICE_SERVICE_ELF) $(ESPEAK_PROGRAM) $(VOICE_DATA_STAMP) tools/cpio_archive.py
	rm -rf $(VOICE_TREE)
	mkdir -p $(VOICE_TREE)/usr/bin $(VOICE_TREE)/usr/share/licenses/espeak-ng
	strip -o $(VOICE_TREE)/usr/bin/ocarina-voice $(VOICE_SERVICE_ELF)
	strip -o $(VOICE_TREE)/usr/bin/espeak-ng $(ESPEAK_PROGRAM)
	cp $(ESPEAK_DIRECTORY)/COPYING $(ESPEAK_DIRECTORY)/COPYING.UCD $(VOICE_TREE)/usr/share/licenses/espeak-ng/
	cd $(VOICE_DATA) && for file in $(VOICE_DATA_FILES); do mkdir -p "$(abspath $(VOICE_TREE))/usr/share/espeak-ng-data/$$(dirname "$$file")" && cp "$$file" "$(abspath $(VOICE_TREE))/usr/share/espeak-ng-data/$$file"; done
	python3 tools/cpio_archive.py $(VOICE_TREE) $@
