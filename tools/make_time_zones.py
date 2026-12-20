#!/usr/bin/env python3
"""Time zone data for the setup wizard and glibc (docs/desktop/setup-wizard.md#time-zone-data).

Compiles the IANA zones of zone.tab with zic -b slim into a cpio archive (/usr/share/zoneinfo), writes the
zone table the wizard reads (names from CLDR) and the world map SVG (Natural Earth countries, the zone bands
of docs/design/world-timezones.svg, a dot per zone city)."""
import argparse
import datetime
import json
import os
import re
import shutil
import subprocess
import sys
import xml.etree.ElementTree as ElementTree
import zoneinfo

from cpio_archive import MODE_DIRECTORY, MODE_FILE, MODE_SYMLINK, write_entries

TZ_SOURCES = ["africa", "antarctica", "asia", "australasia", "europe", "northamerica", "southamerica", "etcetera", "backward"]
EXTRA_ZONES = ["Etc/UTC", "UTC"]            # the default when no zone is chosen
ARCHIVE_ROOT = "usr/share/zoneinfo"
MAP_WIDTH = 1000.0
MAP_HEIGHT = 395.0
DEGREES_PER_UNIT = 0.36                     # 360 degrees over 1000 units, as world-timezones.svg
TOP_LATITUDE = 84.0
SIMPLIFY_TOLERANCE = 0.22                   # map units; a 1376 px wide map shows about 1.4 px per unit
SMALL_RING_AREA = 0.6                       # square units; smaller islands go, unless they are all a country has
SEA_COLOR = "#132131"
LAND_COLOR = "#4a5869"
LAND_STROKE = "#24303d"
CITY_COLOR = "#e8eef5"
# Natural Earth leaves these without an ISO code; they are drawn as plain land.
UNASSIGNED_CODE = "-99"


def read_zone_tab(path):
    """Rows of zone.tab: (country code, latitude, longitude, zone)."""
    rows = []
    with open(path, encoding="utf-8") as zone_tab:
        for line in zone_tab:
            if line.startswith("#") or not line.strip():
                continue
            fields = line.rstrip("\n").split("\t")
            latitude, longitude = parse_coordinates(fields[1])
            rows.append((fields[0], latitude, longitude, fields[2]))
    return rows


def parse_coordinates(text):
    """ISO 6709 +DDMM+DDDMM or +DDMMSS+DDDMMSS from zone.tab, in degrees."""
    match = re.fullmatch(r"([+-]\d{2})(\d{2})(\d{2})?([+-]\d{3})(\d{2})(\d{2})?", text)
    if not match:
        raise ValueError(f"bad coordinates {text}")
    def degrees(sign_degrees, minutes, seconds):
        value = abs(int(sign_degrees)) + int(minutes) / 60 + int(seconds or 0) / 3600
        return -value if sign_degrees.startswith("-") else value
    return degrees(*match.group(1, 2, 3)), degrees(*match.group(4, 5, 6))


def compile_zones(tz_directory, output_directory):
    shutil.rmtree(output_directory, ignore_errors=True)
    sources = [os.path.join(tz_directory, name) for name in TZ_SOURCES]
    subprocess.run(["zic", "-b", "slim", "-d", output_directory, *sources], check=True)


def reference_year(tz_directory):
    """The year of the tz release (its NEWS starts with "Release 2026f"), so the build is reproducible."""
    with open(os.path.join(tz_directory, "NEWS"), encoding="utf-8") as news:
        for line in news:
            match = re.match(r"Release (\d{4})[a-z]", line)
            if match:
                return int(match.group(1))
    raise ValueError("no release in NEWS")


def standard_offset_minutes(zone, year):
    """The smaller of the January and July offsets: the standard time, also south of the equator."""
    offsets = [datetime.datetime(year, month, 15, 12, tzinfo=datetime.timezone.utc).astimezone(zone).utcoffset()
               for month in (1, 7)]
    return int(min(offsets).total_seconds()) // 60


def cldr_tables(cldr_directory, year):
    with open(os.path.join(cldr_directory, "metaZones.json"), encoding="utf-8") as file:
        metazones = json.load(file)["supplemental"]["metaZones"]
    with open(os.path.join(cldr_directory, "timeZoneNames.json"), encoding="utf-8") as file:
        names = json.load(file)["main"]["en"]["dates"]["timeZoneNames"]
    with open(os.path.join(cldr_directory, "territories.json"), encoding="utf-8") as file:
        territories = json.load(file)["main"]["en"]["localeDisplayNames"]["territories"]
    with open(os.path.join(cldr_directory, "timezone.json"), encoding="utf-8") as file:
        keys = json.load(file)["keyword"]["u"]["tz"]
    canonical = {}
    for entry in keys.values():
        if isinstance(entry, dict) and "_alias" in entry:
            aliases = entry["_alias"].split()
            for alias in aliases:
                canonical[alias] = aliases[0]
    golden = {}
    for entry in metazones["metazones"]:
        mapping = entry["mapZone"]
        if mapping["_territory"] == "001":
            golden[mapping["_other"]] = mapping["_type"]   # a CLDR name, compared after canonicalization
    return {"info": metazones["metazoneInfo"]["timezone"], "names": names, "territories": territories,
            "golden": golden, "canonical": canonical, "reference": f"{year}-07-01 00:00"}


def nested(cldr, tree, zone):
    """The CLDR entry of an IANA zone; CLDR keeps the old names (Asia/Calcutta for Asia/Kolkata)."""
    node = tree
    zone = cldr["canonical"].get(zone, zone)
    for part in zone.split("/"):
        if not isinstance(node, dict) or part not in node:
            return None
        node = node[part]
    return node


def metazone_of(cldr, zone):
    """The metazone the zone uses at the reference date (entries without _to are current)."""
    for entry in nested(cldr, cldr["info"], zone) or []:
        uses = entry["usesMetazone"]
        starts, ends = uses.get("_from", ""), uses.get("_to", "9999")
        if starts <= cldr["reference"] < ends:
            return uses["_mzone"]
    return None


def city_name(cldr, zone):
    entry = nested(cldr, cldr["names"]["zone"], zone)
    if isinstance(entry, dict) and "exemplarCity" in entry:
        return entry["exemplarCity"]
    return zone.split("/")[-1].replace("_", " ")


def display_name(cldr, zone, country_name, single_zone_country):
    """"Central European Time": the CLDR metazone's generic name, else "<country or city> Time"."""
    metazone = metazone_of(cldr, zone)
    long_names = (cldr["names"]["metazone"].get(metazone) or {}).get("long", {}) if metazone else {}
    name = long_names.get("generic") or long_names.get("standard")
    if name:
        return name, metazone
    return f"{country_name if single_zone_country else city_name(cldr, zone)} Time", None


def zone_rows(tz_directory, cldr, zoneinfo_directory):
    year = reference_year(tz_directory)
    rows = read_zone_tab(os.path.join(tz_directory, "zone.tab"))
    zones_per_country = {}
    for country, _, _, _ in rows:
        zones_per_country[country] = zones_per_country.get(country, 0) + 1
    zoneinfo.reset_tzpath([os.path.abspath(zoneinfo_directory)])
    table = []
    for country, latitude, longitude, zone in rows:
        country_name = cldr["territories"].get(country, country)
        name, metazone = display_name(cldr, zone, country_name, zones_per_country[country] == 1)
        offset = standard_offset_minutes(zoneinfo.ZoneInfo(zone), year)
        table.append({"zone": zone, "country": country, "latitude": latitude, "longitude": longitude, "offset": offset,
                      "city": city_name(cldr, zone), "country_name": country_name, "name": name, "metazone": metazone})
    mark_golden(table, cldr)
    return sorted(table, key=lambda row: row["zone"])


def mark_golden(table, cldr):
    """One zone per display name is the "Time zone" dropdown's target: CLDR's golden zone, else the first one."""
    chosen = {}
    for row in table:
        key = (row["name"], row["offset"])
        preferred = row["metazone"] and cldr["golden"].get(row["metazone"]) == cldr["canonical"].get(row["zone"], row["zone"])
        if key not in chosen or preferred:
            chosen[key] = row["zone"]
    targets = set(chosen.values())
    for row in table:
        row["golden"] = 1 if row["zone"] in targets else 0


def write_table(table, path):
    with open(path, "w", encoding="utf-8") as output:
        output.write("# zone\tcountry\tlatitude\tlongitude\tstandard offset minutes\tcity\tcountry name\ttime zone name\tdropdown target\n")
        for row in table:
            output.write(f"{row['zone']}\t{row['country']}\t{row['latitude']:.4f}\t{row['longitude']:.4f}\t{row['offset']}\t"
                         f"{row['city']}\t{row['country_name']}\t{row['name']}\t{row['golden']}\n")


# ── Zone archive ────────────────────────────────────────────────────────────

def archive_entries(zoneinfo_directory, zones):
    """Directories, one file per distinct TZif and symbolic links for the zones zic linked to it."""
    directories, entries, first_path_of = set(), [], {}
    for zone in sorted(set(zones)):
        source = os.path.join(zoneinfo_directory, zone)
        status = os.stat(source)
        parts = zone.split("/")
        for depth in range(1, len(parts)):
            directories.add("/".join(parts[:depth]))
        key = (status.st_dev, status.st_ino)
        target = os.path.realpath(source)
        if os.path.islink(source):
            entries.append((zone, MODE_SYMLINK, os.path.relpath(target, os.path.dirname(source)).encode()))
        elif key in first_path_of:
            relative = os.path.relpath(first_path_of[key], os.path.dirname(zone) or ".")
            entries.append((zone, MODE_SYMLINK, relative.encode()))
        else:
            first_path_of[key] = zone
            with open(source, "rb") as file:
                entries.append((zone, MODE_FILE, file.read()))
    targets = {os.path.normpath(os.path.join(os.path.dirname(zone), data.decode())) for zone, mode, data in entries if mode == MODE_SYMLINK}
    missing = targets - {zone for zone, _, _ in entries}
    if missing:
        raise ValueError(f"links to zones outside the archive: {sorted(missing)}")
    return sorted(directories), entries


def write_archive(zoneinfo_directory, zones, path):
    directories, entries = archive_entries(zoneinfo_directory, zones)
    components = ["usr", "usr/share", ARCHIVE_ROOT] + [f"{ARCHIVE_ROOT}/{name}" for name in directories]
    write_entries([(component, MODE_DIRECTORY, b"") for component in components] +
                  [(f"{ARCHIVE_ROOT}/{zone}", mode, data) for zone, mode, data in entries], path)


# ── World map ───────────────────────────────────────────────────────────────

def project(longitude, latitude):
    return (longitude + 180.0) / DEGREES_PER_UNIT, (TOP_LATITUDE - latitude) / DEGREES_PER_UNIT


def perpendicular_distance(point, start, end):
    (x, y), (x1, y1), (x2, y2) = point, start, end
    dx, dy = x2 - x1, y2 - y1
    length_squared = dx * dx + dy * dy
    if length_squared == 0:
        return ((x - x1) ** 2 + (y - y1) ** 2) ** 0.5
    return abs(dy * x - dx * y + x2 * y1 - y2 * x1) / length_squared ** 0.5


def simplify(points, tolerance):
    """Douglas-Peucker with an explicit stack."""
    if len(points) < 3:
        return points
    keep = [False] * len(points)
    keep[0] = keep[-1] = True
    stack = [(0, len(points) - 1)]
    while stack:
        first, last = stack.pop()
        farthest, distance = None, tolerance
        for index in range(first + 1, last):
            candidate = perpendicular_distance(points[index], points[first], points[last])
            if candidate > distance:
                farthest, distance = index, candidate
        if farthest is not None:
            keep[farthest] = True
            stack += [(first, farthest), (farthest, last)]
    return [point for point, kept in zip(points, keep) if kept]


def ring_area(points):
    return abs(sum(x1 * y2 - x2 * y1 for (x1, y1), (x2, y2) in zip(points, points[1:] + points[:1]))) / 2


def simplify_ring(ring):
    points = [project(longitude, latitude) for longitude, latitude in ring]
    if points[0] == points[-1]:
        points = points[:-1]
    # A closed ring is split at its farthest point from the start, so both halves have distinct ends.
    split = max(range(len(points)), key=lambda index: (points[index][0] - points[0][0]) ** 2 + (points[index][1] - points[0][1]) ** 2)
    simplified = simplify(points[:split + 1], SIMPLIFY_TOLERANCE)[:-1] + simplify(points[split:] + points[:1], SIMPLIFY_TOLERANCE)[:-1]
    rounded = []
    for x, y in simplified:
        point = (round(x, 1), round(y, 1))
        if not rounded or rounded[-1] != point:
            rounded.append(point)
    return rounded


def number(value):
    text = f"{value:.1f}".rstrip("0").rstrip(".")
    return "0" if text in ("-0", "") else text


def joined(numbers):
    """SVG number list: a minus sign separates on its own, so only positive numbers need a space."""
    text = ""
    for value in numbers:
        text += value if not text or value.startswith("-") else " " + value
    return text


def ring_path(points):
    deltas = []
    for previous, point in zip(points, points[1:]):
        deltas += [number(round(point[0] - previous[0], 1)), number(round(point[1] - previous[1], 1))]
    return f"M{joined([number(points[0][0]), number(points[0][1])])}l{joined(deltas)}z"


def country_paths(countries_path):
    with open(countries_path, encoding="utf-8") as file:
        features = json.load(file)["features"]
    paths = []
    for feature in features:
        code = feature["properties"]["ISO_A2_EH"]
        geometry = feature["geometry"]
        polygons = geometry["coordinates"] if geometry["type"] == "MultiPolygon" else [geometry["coordinates"]]
        rings = [simplify_ring(polygon[0]) for polygon in polygons if max(latitude for _, latitude in polygon[0]) > -58.0]
        rings = [ring for ring in rings if len(ring) >= 3]
        if not rings:
            continue
        largest = max(rings, key=ring_area)
        kept = [ring for ring in rings if ring is largest or ring_area(ring) >= SMALL_RING_AREA]
        identifier = f"land:{code}" if code != UNASSIGNED_CODE else "land"
        paths.append(f'<path id="{identifier}" d="{"".join(ring_path(ring) for ring in kept)}"/>')
    return paths


def zone_band_paths(svg_path):
    """The zone bands of the mockup's map, ids "zone:<minutes east of UTC>"."""
    namespace = "{http://www.w3.org/2000/svg}"
    root = ElementTree.parse(svg_path).getroot()
    paths = []
    for group in root.iter(f"{namespace}g"):
        if group.get("class") != "zones":
            continue
        for path in group.iter(f"{namespace}path"):
            match = re.fullmatch(r"utc-(minus|plus)-(\d+)(?:-(\d+))?", path.get("id", ""))
            minutes = int(match.group(2)) * 60 + int(match.group(3) or 0)
            paths.append(f'<path id="zone:{-minutes if match.group(1) == "minus" else minutes}" d="{path.get("d")}"/>')
    return paths


def write_map(table, countries_path, zones_svg_path, path):
    cities = []
    for row in table:
        x, y = project(row["longitude"], row["latitude"])
        if 0 <= y <= MAP_HEIGHT:
            cities.append(f'<circle cx="{number(x)}" cy="{number(y)}" r="1.2"/>')
    with open(path, "w", encoding="utf-8") as output:
        output.write(f'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 {MAP_WIDTH:g} {MAP_HEIGHT:g}" width="{MAP_WIDTH:g}" height="{MAP_HEIGHT:g}">\n')
        output.write("<!-- Natural Earth (public domain) countries and time zones, made by tools/make_time_zones.py -->\n")
        output.write(f'<rect id="sea" width="{MAP_WIDTH:g}" height="{MAP_HEIGHT:g}" fill="{SEA_COLOR}"/>\n')
        output.write('<g fill="#ffffff" fill-opacity="0" stroke="#a9c1d8" stroke-opacity=".14" stroke-width=".5">\n')
        output.write("\n".join(zone_band_paths(zones_svg_path)) + "\n</g>\n")
        output.write(f'<g fill="{LAND_COLOR}" stroke="{LAND_STROKE}" stroke-width=".4" stroke-linejoin="round">\n')
        output.write("\n".join(country_paths(countries_path)) + "\n</g>\n")
        output.write(f'<g id="cities" fill="{CITY_COLOR}" fill-opacity=".4">\n' + "\n".join(cities) + "\n</g>\n</svg>\n")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--tz", required=True, help="IANA tz source directory")
    parser.add_argument("--cldr", required=True, help="directory with CLDR metaZones.json, timeZoneNames.json, territories.json, timezone.json")
    parser.add_argument("--countries", required=True, help="Natural Earth ne_50m_admin_0_countries.geojson")
    parser.add_argument("--zones-svg", required=True, help="docs/design/world-timezones.svg")
    parser.add_argument("--output", required=True, help="output directory")
    arguments = parser.parse_args()
    os.makedirs(arguments.output, exist_ok=True)
    zoneinfo_directory = os.path.join(arguments.output, "zoneinfo")
    compile_zones(arguments.tz, zoneinfo_directory)
    table = zone_rows(arguments.tz, cldr_tables(arguments.cldr, reference_year(arguments.tz)), zoneinfo_directory)
    write_table(table, os.path.join(arguments.output, "time-zones.table"))
    write_archive(zoneinfo_directory, [row["zone"] for row in table] + EXTRA_ZONES, os.path.join(arguments.output, "zoneinfo.cpio"))
    write_map(table, arguments.countries, arguments.zones_svg, os.path.join(arguments.output, "world-map.svg"))
    shutil.rmtree(zoneinfo_directory)
    return 0


if __name__ == "__main__":
    sys.exit(main())
