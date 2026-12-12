// Builds the parts mockup screens share (wallpaper, desktop icons, taskbar, Start menu, File Explorer) and shows the hash route.

const APPLICATIONS = {
  files: { name: "Files", icon: "ic_fluent_document_folder_24_color" },
  browser: { name: "Browser", icon: "ic_fluent_globe_24_color" },
  terminal: { name: "Terminal", icon: "ic_fluent_window_console_20_regular" },
  store: { name: "Store", icon: "ic_fluent_building_store_24_color" },
  games: { name: "Games", icon: "ic_fluent_trophy_48_color" },
  settings: { name: "Settings", icon: "ic_fluent_settings_48_color" },
  mail: { name: "Mail", icon: "ic_fluent_mail_48_color" },
  photos: { name: "Photos", icon: "ic_fluent_image_48_color" },
  music: { name: "Music", icon: "ic_fluent_headphones_48_color" },
  video: { name: "Video", icon: "ic_fluent_video_48_color" },
  notes: { name: "Notes", icon: "ic_fluent_notebook_32_color" },
  calculator: { name: "Calculator", icon: "ic_fluent_calculator_24_regular" },
  calendar: { name: "Calendar", icon: "ic_fluent_calendar_48_color" },
  "task-manager": { name: "Task Manager", icon: "ic_fluent_data_area_32_color" },
  "text-editor": { name: "Text Editor", icon: "ic_fluent_document_edit_24_color" },
  camera: { name: "Camera", icon: "ic_fluent_camera_24_color" },
  maps: { name: "Maps", icon: "ic_fluent_location_ripple_24_color" },
  weather: { name: "Weather", icon: "ic_fluent_weather_sunny_low_48_color" },
  steam: { name: "Steam", icon: "ic_fluent_game_chat_20_color" },
};
const TASKBAR_PINNED = ["files", "browser", "terminal", "store", "games", "settings"];
const START_PINNED = ["browser", "files", "terminal", "store", "games", "settings", "mail", "photos", "music",
  "video", "notes", "calculator", "calendar", "task-manager", "text-editor", "camera", "maps", "weather"];
const START_RECOMMENDED = [
  { icon: "ic_fluent_arrow_square_down_32_color", name: "setup.exe", detail: "Recently added" },
  { icon: "ic_fluent_document_text_48_color", name: "Roadmap.md", detail: "11:58" },
  { icon: "ic_fluent_puzzle_piece_48_color", name: "supertux2", detail: "Yesterday 21:40" },
  { icon: "ic_fluent_image_48_color", name: "wallpaper-aurora.png", detail: "Dec 9" },
];
const EXPLORER_COMMANDS = ["ic_fluent_cut_20_regular", "ic_fluent_copy_20_regular", "ic_fluent_clipboard_paste_20_regular",
  "ic_fluent_share_20_regular", "ic_fluent_delete_20_regular"];
const EXPLORER_NAVIGATION = [
  { icon: "ic_fluent_home_20_regular", name: "Home" },
  "divider",
  { icon: "ic_fluent_desktop_20_regular", name: "Desktop" },
  { icon: "ic_fluent_arrow_download_20_regular", name: "Downloads" },
  { icon: "ic_fluent_document_20_regular", name: "Documents", selected: true },
  { icon: "ic_fluent_image_20_regular", name: "Pictures" },
  { icon: "ic_fluent_music_note_2_20_regular", name: "Music" },
  { icon: "ic_fluent_video_20_regular", name: "Videos" },
  { icon: "ic_fluent_games_20_regular", name: "Games" },
  "divider",
  { icon: "ic_fluent_hard_drive_20_regular", name: "OcarinaOs (C:)", used: "34%" },
  { icon: "ic_fluent_hard_drive_20_regular", name: "Games (D:)", used: "62%" },
  { icon: "ic_fluent_folder_link_20_regular", name: "Linux root (/)" },
  { icon: "ic_fluent_globe_desktop_20_regular", name: "Network" },
];
const EXPLORER_FILES = [
  { icon: "ic_fluent_arrow_square_down_32_color", name: "setup.exe", modified: "12/12/2026 13:05", type: "Application", runsAs: "Windows", size: "84.2 MB", selected: true },
  { icon: "ic_fluent_puzzle_piece_48_color", name: "supertux2", modified: "12/11/2026 21:40", type: "Application", runsAs: "Linux", size: "31.6 MB" },
  { icon: "ic_fluent_box_24_regular", name: "chrome-stable.deb", modified: "12/11/2026 18:12", type: "Package", runsAs: "Linux", size: "112 MB" },
  { icon: "ic_fluent_settings_48_color", name: "ocarina-settings", modified: "12/10/2026 09:30", type: "Application", runsAs: "Native", size: "1.2 MB" },
  { icon: "ic_fluent_document_text_48_color", name: "Roadmap.md", modified: "12/12/2026 11:58", type: "Markdown", size: "4 KB" },
  { icon: "ic_fluent_image_48_color", name: "wallpaper-aurora.png", modified: "12/09/2026 16:22", type: "PNG image", size: "2.4 MB" },
  { icon: "ic_fluent_document_text_48_color", name: "Notes.txt", modified: "12/08/2026 08:14", type: "Text", size: "1 KB" },
];
const WALLPAPER_WAVES = `
  <svg viewBox="0 0 1920 1080" preserveAspectRatio="none">
    <defs>
      <linearGradient id="wave-a" x1="0" y1="0" x2="1" y2="0"><stop offset="0" stop-color="#4cc2ff" stop-opacity="0"/><stop offset="0.5" stop-color="#4cc2ff" stop-opacity="0.35"/><stop offset="1" stop-color="#c05bff" stop-opacity="0"/></linearGradient>
      <linearGradient id="wave-b" x1="0" y1="0" x2="1" y2="0"><stop offset="0" stop-color="#8c52ff" stop-opacity="0"/><stop offset="0.6" stop-color="#8c52ff" stop-opacity="0.3"/><stop offset="1" stop-color="#00c8aa" stop-opacity="0"/></linearGradient>
    </defs>
    <path d="M0 720 C 400 560, 800 860, 1200 640 S 1700 520, 1920 600" stroke="url(#wave-a)" stroke-width="3" fill="none"/>
    <path d="M0 760 C 420 610, 820 900, 1220 690 S 1720 570, 1920 650" stroke="url(#wave-a)" stroke-width="1.5" fill="none"/>
    <path d="M0 820 C 380 700, 860 960, 1260 760 S 1740 650, 1920 720" stroke="url(#wave-b)" stroke-width="2.5" fill="none"/>
    <path d="M0 300 C 500 180, 900 420, 1400 260 S 1800 200, 1920 240" stroke="url(#wave-b)" stroke-width="1.5" fill="none"/>
  </svg>`;

function iconImage(name) {
  return `<img class="icon" src="icons/${name}.svg" alt="">`;
}

function folderWithEmblem(emblem) {
  return `<span class="folder-with-emblem">${iconImage("folder")}${iconImage(emblem)}</span>`;
}

function listFromAttribute(element, attribute) {
  return (element.dataset[attribute] || "").split(" ").filter(Boolean);
}

function buildTaskbarSearch(focused) {
  return `<div class="taskbar-search${focused ? " focused" : ""}">${iconImage("ic_fluent_search_20_regular")}${focused ? "steam" : "Search"}</div>`;
}

function buildTaskbarButton(applicationId, taskbar) {
  const classes = ["taskbar-button"];
  if (listFromAttribute(taskbar, "running").includes(applicationId)) classes.push("running");
  if (taskbar.dataset.active === applicationId) classes.push("active");
  const badge = listFromAttribute(taskbar, "badges").find((entry) => entry.startsWith(applicationId + ":"));
  const badgeMarkup = badge ? `<span class="taskbar-badge">${badge.split(":")[1]}</span>` : "";
  return `<div class="${classes.join(" ")}">${iconImage(APPLICATIONS[applicationId].icon)}${badgeMarkup}</div>`;
}

function buildTaskbar(taskbar) {
  const startClass = taskbar.dataset.startPressed !== undefined ? "taskbar-button pressed" : "taskbar-button";
  const applications = TASKBAR_PINNED.concat(listFromAttribute(taskbar, "extra"));
  taskbar.innerHTML = `
    <div class="taskbar-apps">
      <div class="${startClass}"><span class="ocarina-logo"></span></div>
      ${buildTaskbarSearch(taskbar.dataset.searchFocused !== undefined)}
      <div class="taskbar-button">${iconImage("ic_fluent_window_multiple_24_regular")}</div>
      ${applications.map((applicationId) => buildTaskbarButton(applicationId, taskbar)).join("")}
    </div>
    <div class="tray">
      <div class="tray-group tray-chevron">${iconImage("ic_fluent_chevron_up_16_regular")}</div>
      <div class="tray-group keyboard-layout">HU</div>
      <div class="tray-group hover">${iconImage("ic_fluent_network_adapter_16_regular")}${iconImage("ic_fluent_speaker_2_20_regular")}</div>
      <div class="clock">14:32<br>12/12/2026</div>
      <div class="tray-group">${iconImage("ic_fluent_alert_24_color")}</div>
    </div>`;
}

function buildStartMenu(startMenu) {
  const tiles = START_PINNED.map((applicationId) => {
    const hover = applicationId === "files" ? " hover" : "";
    return `<div class="app-tile${hover}">${iconImage(APPLICATIONS[applicationId].icon)}${APPLICATIONS[applicationId].name}</div>`;
  }).join("");
  const recommended = START_RECOMMENDED.map((item) =>
    `<div class="recommended-item">${iconImage(item.icon)}<div><b>${item.name}</b><small>${item.detail}</small></div></div>`).join("");
  startMenu.innerHTML = `
    <div class="start-search">${iconImage("ic_fluent_search_20_regular")}Search for apps, settings, and documents</div>
    <div class="start-section">
      <div class="start-section-header"><b>Pinned</b><span class="pill-button">All apps${iconImage("ic_fluent_chevron_right_16_regular")}</span></div>
      <div class="app-grid">${tiles}</div>
    </div>
    <div class="start-section">
      <div class="start-section-header"><b>Recommended</b><span class="pill-button">More${iconImage("ic_fluent_chevron_right_16_regular")}</span></div>
      <div class="recommended">${recommended}</div>
    </div>
    <div class="start-footer">
      <div class="avatar">U</div>Ocarina User
      <div class="power">${iconImage("ic_fluent_power_24_regular")}</div>
    </div>`;
}

function buildCaptionButtons(closeHover) {
  const closeClass = closeHover ? ` class="close-hover"` : "";
  return `<span>${iconImage("ic_fluent_subtract_16_regular")}</span><span>${iconImage("ic_fluent_maximize_16_regular")}</span>` +
    `<span${closeClass}>${iconImage("ic_fluent_dismiss_16_regular")}</span>`;
}

function buildNavigationItem(item) {
  if (item === "divider") return `<div class="navigation-divider"></div>`;
  const selected = item.selected ? " selected" : "";
  const meter = item.used ? `<span class="drive-meter"><i style="width:${item.used}"></i></span>` : "";
  return `<div class="navigation-item${selected}">${iconImage(item.icon)}${item.name}${meter}</div>`;
}

function buildFileRow(file) {
  const runsAs = file.runsAs ? `<span class="personality ${file.runsAs.toLowerCase()}">${file.runsAs}</span>` : "—";
  return `<tr${file.selected ? ` class="selected"` : ""}><td><div class="file-name">${iconImage(file.icon)}${file.name}</div></td>` +
    `<td class="muted">${file.modified}</td><td class="muted">${file.type}</td><td${file.runsAs ? "" : ` class="muted"`}>${runsAs}</td>` +
    `<td class="muted" style="text-align:right">${file.size}</td></tr>`;
}

function buildExplorer(explorer) {
  const tabClose = `<span class="tab-close">${iconImage("ic_fluent_dismiss_16_regular")}</span>`;
  const chevron = `<span class="separator">${iconImage("ic_fluent_chevron_right_16_regular")}</span>`;
  explorer.innerHTML = `
  <div class="tabbar">
    <div class="tab active">${iconImage("ic_fluent_document_20_regular")}Documents${tabClose}</div>
    <div class="tab">${iconImage("ic_fluent_arrow_download_20_regular")}Downloads${tabClose}</div>
    <div class="tab-new">${iconImage("ic_fluent_add_20_regular")}</div>
    <div class="window-controls" style="height:42px">${buildCaptionButtons(explorer.dataset.closeHover !== undefined)}</div>
  </div>
  <div class="addressbar">
    <div class="nav-button">${iconImage("ic_fluent_arrow_left_20_regular")}</div>
    <div class="nav-button" style="opacity:.4">${iconImage("ic_fluent_arrow_right_20_regular")}</div>
    <div class="nav-button">${iconImage("ic_fluent_arrow_up_20_regular")}</div>
    <div class="nav-button">${iconImage("ic_fluent_arrow_clockwise_20_regular")}</div>
    <div class="breadcrumb">${iconImage("ic_fluent_home_20_regular")}${chevron}Home${chevron}Documents</div>
    <div class="search">${iconImage("ic_fluent_search_20_regular")}Search Documents</div>
  </div>
  <div class="commandbar">
    <div class="command primary">${iconImage("ic_fluent_add_20_regular")}New</div>
    <div class="command-divider"></div>
    ${EXPLORER_COMMANDS.map((icon) => `<div class="command">${iconImage(icon)}</div>`).join("")}
    <div class="command-divider"></div>
    <div class="command">${iconImage("ic_fluent_arrow_sort_20_regular")}Sort${iconImage("ic_fluent_chevron_down_16_regular")}</div>
    <div class="command">${iconImage("ic_fluent_text_bullet_list_ltr_20_regular")}View${iconImage("ic_fluent_chevron_down_16_regular")}</div>
  </div>
  <div class="explorer-body">
    <div class="navigation-pane">${EXPLORER_NAVIGATION.map(buildNavigationItem).join("")}</div>
    <div class="content">
      <div class="section-title">Folders <small>4 items</small></div>
      <div class="folder-grid">
        <div class="folder-card">${iconImage("folder")}<div><b>Projects</b><small>12 items</small></div></div>
        <div class="folder-card">${folderWithEmblem("ic_fluent_image_48_color")}<div><b>Screenshots</b><small>48 items</small></div></div>
        <div class="folder-card">${folderWithEmblem("ic_fluent_trophy_48_color")}<div><b>Saved Games</b><small>7 items</small></div></div>
        <div class="folder-card">${iconImage("folder")}<div><b>Invoices</b><small>23 items</small></div></div>
      </div>
      <div class="section-title">Files</div>
      <table class="file-table">
        <tr><th style="width:42%">Name</th><th>Date modified</th><th>Type</th><th>Runs as</th><th style="text-align:right">Size</th></tr>
        ${EXPLORER_FILES.map(buildFileRow).join("")}
      </table>
    </div>
  </div>
  <div class="statusbar"><span>11 items</span><span>1 item selected · 84.2 MB</span></div>`;
}

function buildDesktopIcons(desktopIcons) {
  desktopIcons.innerHTML = `
    <div class="desktop-icon">${iconImage("ic_fluent_laptop_48_color")}This PC</div>
    <div class="desktop-icon">${iconImage("ic_fluent_bin_recycle_24_regular")}Trash</div>
    <div class="desktop-icon">${folderWithEmblem("ic_fluent_trophy_48_color")}Games</div>`;
}

function showRoute() {
  const route = location.hash.slice(1) || document.body.dataset.defaultRoute;
  document.body.dataset.route = route;
  document.querySelectorAll("[data-routes]").forEach((element) => {
    element.hidden = !listFromAttribute(element, "routes").includes(route);
  });
  document.querySelectorAll("[data-selected-on]").forEach((element) => {
    element.classList.toggle("selected", listFromAttribute(element, "selectedOn").includes(route));
  });
}

document.querySelectorAll(".wallpaper").forEach((wallpaper) => { wallpaper.innerHTML = WALLPAPER_WAVES; });
document.querySelectorAll(".desktop-icons").forEach(buildDesktopIcons);
document.querySelectorAll(".taskbar").forEach(buildTaskbar);
document.querySelectorAll(".start-menu").forEach(buildStartMenu);
document.querySelectorAll(".window.explorer").forEach(buildExplorer);
showRoute();
