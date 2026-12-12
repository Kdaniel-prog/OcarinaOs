// Builds the parts every mockup screen shares (wallpaper, desktop icons, taskbar, Start menu) and shows the hash route.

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
document.querySelectorAll("[data-folder-emblem]").forEach((element) => {
  element.outerHTML = folderWithEmblem(element.dataset.folderEmblem);
});
showRoute();
