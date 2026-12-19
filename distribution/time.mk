# ── Clock and time zones (docs/desktop/time-sync.md, docs/desktop/setup-wizard.md#time-zone-data) ──────────────────────────────────────
# IANA tzdata compiled by the host's zic, CLDR names and Natural Earth countries: release files checked by sha256.

TIME_BUILD              := build/time
TZ_VERSION              := 2026f
TZ_DIRECTORY            := third_party/tz
TZ_ZONE_TABLE           := $(TZ_DIRECTORY)/zone.tab
CLDR_VERSION            := 49.0.0
CLDR_DIRECTORY          := third_party/cldr
CLDR_URL                := https://raw.githubusercontent.com/unicode-org/cldr-json/$(CLDR_VERSION)
CLDR_FILES              := $(CLDR_DIRECTORY)/metaZones.json $(CLDR_DIRECTORY)/timeZoneNames.json $(CLDR_DIRECTORY)/territories.json \
                           $(CLDR_DIRECTORY)/timezone.json $(CLDR_DIRECTORY)/LICENSE
NATURAL_EARTH_DIRECTORY := third_party/natural-earth
NATURAL_EARTH_COUNTRIES := $(NATURAL_EARTH_DIRECTORY)/ne_50m_admin_0_countries.geojson
TIME_ZONE_ARCHIVE       := $(TIME_BUILD)/zoneinfo.cpio
TIME_ZONE_TABLE         := $(TIME_BUILD)/time-zones.table
WORLD_MAP               := $(TIME_BUILD)/world-map.svg
TIME_SYNC_SOURCES       := $(wildcard distribution/userspace/time_sync/*.c)
TIME_SYNC_OBJECTS       := $(patsubst distribution/userspace/time_sync/%.c,$(TIME_BUILD)/time_sync/%.o,$(TIME_SYNC_SOURCES))
SYSTEM_CLOCK_OBJECT     := $(TIME_BUILD)/time_sync/system_clock.o
TIME_SYNC_ELF           := $(TIME_BUILD)/ocarina-time-sync
TIME_OUTPUTS            := $(TIME_ZONE_ARCHIVE) $(TIME_ZONE_TABLE) $(WORLD_MAP) $(TIME_SYNC_ELF)

-include $(TIME_SYNC_OBJECTS:.o=.d)

$(TZ_ZONE_TABLE):
	bash tools/fetch_release.sh https://github.com/eggert/tz/archive/refs/tags/$(TZ_VERSION).tar.gz \
	    2fe4b4f27f75beea17970dfdd242ffb7f099fad9447950a39d0fe8eae522d8e2 $(TZ_DIRECTORY)
	touch $@

$(CLDR_DIRECTORY)/metaZones.json:
	bash tools/fetch_release.sh $(CLDR_URL)/cldr-json/cldr-core/supplemental/metaZones.json \
	    636f6a10e446af672cb45767a8f7d0093a9d45ccf6e0c9c6a62c22e8d89f3861 $(CLDR_DIRECTORY)

$(CLDR_DIRECTORY)/timeZoneNames.json:
	bash tools/fetch_release.sh $(CLDR_URL)/cldr-json/cldr-dates-full/main/en/timeZoneNames.json \
	    094ebe6164483f3c3745496d0810ae52049b2e28ba4aaed22a7c435f65944e91 $(CLDR_DIRECTORY)

$(CLDR_DIRECTORY)/territories.json:
	bash tools/fetch_release.sh $(CLDR_URL)/cldr-json/cldr-localenames-full/main/en/territories.json \
	    1326fb3bcdf8b8cf63df73ea02ea7f8bf7a8362cbb60bd12bcdb53f3ad22bf04 $(CLDR_DIRECTORY)

$(CLDR_DIRECTORY)/timezone.json:
	bash tools/fetch_release.sh $(CLDR_URL)/cldr-json/cldr-bcp47/bcp47/timezone.json \
	    e9ba00dc084c02f427660e5009724159478efac4e1663d2d0cacab17d733a7af $(CLDR_DIRECTORY)

$(CLDR_DIRECTORY)/LICENSE:
	bash tools/fetch_release.sh $(CLDR_URL)/LICENSE 220ba0e1c43b99530d2d5bdb892a99dca0989414f51ab695ecd90163eaa1ec3b $(CLDR_DIRECTORY)

$(NATURAL_EARTH_COUNTRIES):
	bash tools/fetch_release.sh https://raw.githubusercontent.com/nvkelso/natural-earth-vector/v5.1.2/geojson/ne_50m_admin_0_countries.geojson \
	    3e458fc036ad0a66411f2c1e6cac49c5d7bfb81cb1123bc513b22511a2b7fdeb $(NATURAL_EARTH_DIRECTORY)

$(TIME_ZONE_ARCHIVE) $(TIME_ZONE_TABLE) $(WORLD_MAP) &: tools/make_time_zones.py $(TZ_ZONE_TABLE) $(CLDR_FILES) $(NATURAL_EARTH_COUNTRIES) docs/design/world-timezones.svg
	python3 tools/make_time_zones.py --tz $(TZ_DIRECTORY) --cldr $(CLDR_DIRECTORY) --countries $(NATURAL_EARTH_COUNTRIES) \
	    --zones-svg docs/design/world-timezones.svg --output $(TIME_BUILD)

$(TIME_BUILD)/time_sync/%.o: distribution/userspace/time_sync/%.c
	@mkdir -p $(TIME_BUILD)/time_sync
	gcc $(WAYLAND_CFLAGS) -c $< -o $@
	@echo "[CC] $<"

$(TIME_SYNC_ELF): $(TIME_SYNC_OBJECTS)
	gcc $^ -o $@
	@echo "[LD] $@"

# $(call time_files_install,<staging tree>): the daemon, the zone archive (a boot module unpacked by the kernel), the table and the map.
define time_files_install
	mkdir -p $(1)/usr/bin $(1)/usr/share/ocarina $(1)/usr/share/licenses/cldr
	strip -o $(1)/usr/bin/ocarina-time-sync $(TIME_SYNC_ELF)
	cp $(TIME_ZONE_ARCHIVE) $(TIME_ZONE_TABLE) $(WORLD_MAP) $(1)/usr/share/ocarina/
	cp $(CLDR_DIRECTORY)/LICENSE $(1)/usr/share/licenses/cldr/LICENSE.txt
endef
