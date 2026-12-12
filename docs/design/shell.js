// Builds the parts every mockup screen shares (wallpaper, desktop icons, taskbar, Start menu) and shows the hash route.

const APPLICATIONS = {
  files: { name: "Files", icon: "folder" },
  browser: { name: "Browser", icon: "internet-web-browser" },
  terminal: { name: "Terminal", icon: "utilities-terminal" },
  store: { name: "Store", icon: "system-installer" },
  games: { name: "Games", icon: "input-gaming" },
  settings: { name: "Settings", icon: "applications-system" },
  mail: { name: "Mail", icon: "internet-mail" },
  photos: { name: "Photos", icon: "image-x-generic" },
  music: { name: "Music", icon: "audio-x-generic" },
  video: { name: "Video", icon: "video-x-generic" },
  notes: { name: "Notes", icon: "accessories-text-editor" },
  calculator: { name: "Calculator", icon: "accessories-calculator" },
  calendar: { name: "Calendar", icon: "office-calendar" },
  "task-manager": { name: "Task Manager", icon: "utilities-system-monitor" },
  help: { name: "Help", icon: "help-browser" },
  camera: { name: "Camera", icon: "camera-photo" },
  chat: { name: "Chat", icon: "internet-group-chat" },
  weather: { name: "Weather", icon: "weather-few-clouds" },
  steam: { name: "Steam", icon: "applications-games" },
};
const TASKBAR_PINNED = ["files", "browser", "terminal", "store", "games", "settings"];
const START_PINNED = ["browser", "files", "terminal", "store", "games", "settings", "mail", "photos", "music",
  "video", "notes", "calculator", "calendar", "task-manager", "help", "camera", "chat", "weather"];
const START_RECOMMENDED = [
  { icon: "application-x-executable", name: "setup.exe", detail: "Recently added" },
  { icon: "text-x-generic", name: "Roadmap.md", detail: "11:58" },
  { icon: "face-smile-big", name: "supertux2", detail: "Yesterday 21:40" },
  { icon: "image-x-generic", name: "wallpaper-aurora.png", detail: "Dec 9" },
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

function buildTaskbarSearch(mode) {
  if (mode === "hidden") return "";
  if (mode === "icon") return `<div class="taskbar-button">${iconImage("system-search")}</div>`;
  const focused = mode === "focused";
  return `<div class="taskbar-search${focused ? " focused" : ""}">${iconImage("system-search")}${focused ? "steam" : "Search"}</div>`;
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
      ${buildTaskbarSearch(taskbar.dataset.search || "box")}
      <div class="taskbar-button">${iconImage("preferences-system-windows")}</div>
      ${applications.map((applicationId) => buildTaskbarButton(applicationId, taskbar)).join("")}
    </div>
    <div class="tray">
      <div class="tray-group tray-chevron">⌃</div>
      <div class="tray-group keyboard-layout">HU</div>
      <div class="tray-group hover">${iconImage("network-wired")}${iconImage("audio-volume-high")}</div>
      <div class="clock">14:32<br>12/12/2026</div>
      <div class="tray-group">${iconImage("dialog-information")}</div>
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
    <div class="start-search">${iconImage("system-search")}Search for apps, settings, and documents</div>
    <div class="start-section">
      <div class="start-section-header"><b>Pinned</b><span class="pill-button">All apps ›</span></div>
      <div class="app-grid">${tiles}</div>
    </div>
    <div class="start-section">
      <div class="start-section-header"><b>Recommended</b><span class="pill-button">More ›</span></div>
      <div class="recommended">${recommended}</div>
    </div>
    <div class="start-footer">
      <div class="avatar">U</div>Ocarina User
      <div class="power">${iconImage("system-shutdown")}</div>
    </div>`;
}

function buildDesktopIcons(desktopIcons) {
  desktopIcons.innerHTML = `
    <div class="desktop-icon">${iconImage("computer")}This PC</div>
    <div class="desktop-icon">${iconImage("user-trash")}Trash</div>
    <div class="desktop-icon">${folderWithEmblem("input-gaming")}Games</div>`;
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
