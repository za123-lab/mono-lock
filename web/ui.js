// DOM 引用、章节表与图标。集中在这里，改 id 只改一处（app.js 只管逻辑与渲染）。

/** 章节表：顺序即导航顺序；group 用于桌面侧栏分组，primary 用于手机底部导航。 */
export const CHAPTERS = Object.freeze([
  { id: "overview", label: "设备总览", short: "总览", icon: "home", group: "工作台", primary: true },
  { id: "records", label: "开锁记录", short: "记录", icon: "history", group: "工作台", primary: true },
  { id: "alerts", label: "告警中心", short: "告警", icon: "bell", group: "工作台" },
  { id: "users", label: "人员管理", short: "人员", icon: "users", group: "通行管理", primary: true },
  { id: "cards", label: "RFID 卡片", short: "卡片", icon: "card", group: "通行管理", primary: true },
  { id: "finger", label: "指纹管理", short: "指纹", icon: "fingerprint", group: "通行管理" },
  { id: "password", label: "密码管理", short: "密码", icon: "key", group: "通行管理" },
  { id: "temp", label: "访客通行", short: "访客", icon: "ticket", group: "通行管理" },
  { id: "attendance", label: "考勤管理", short: "考勤", icon: "calendar", group: "组织与系统" },
  { id: "settings", label: "系统设置", short: "设置", icon: "sliders", group: "组织与系统" },
]);

/** 线性图标（24×24，统一 1.8 笔宽，圆头圆角）。 */
const ICON_PATHS = {
  home: '<path d="M3 10.8 12 3.2l9 7.6"/><path d="M5.2 9.4V20a1 1 0 0 0 1 1h11.6a1 1 0 0 0 1-1V9.4"/><path d="M9.6 21v-6.2h4.8V21"/>',
  history: '<path d="M3.2 12a8.8 8.8 0 1 0 2.7-6.4L3 8.2"/><path d="M3.2 3.6v4.8h4.8"/><path d="M12 7.6V12l3 1.8"/>',
  bell: '<path d="M18 8.4a6 6 0 0 0-12 0c0 6.4-2.6 6.8-2.6 8.6h17.2c0-1.8-2.6-2.2-2.6-8.6Z"/><path d="M10 20.4h4"/>',
  users: '<path d="M16 20.6v-1.8a3.8 3.8 0 0 0-3.8-3.8H6.4A3.8 3.8 0 0 0 2.6 18.8v1.8"/><circle cx="9.3" cy="7.4" r="3.8"/><path d="M21.4 20.6v-1.8a3.8 3.8 0 0 0-2.8-3.6"/><path d="M15.6 3.8a3.8 3.8 0 0 1 0 7.2"/>',
  card: '<rect x="2.6" y="5" width="18.8" height="14" rx="2.6"/><path d="M2.6 9.6h18.8"/><path d="M6.4 15h3.8"/>',
  fingerprint: '<path d="M12 10a2 2 0 0 0-2 2c0 1-.1 2.5-.3 4"/><path d="M14 13.1c0 2.4 0 6.4-1 8.9"/><path d="M17.3 21c.1-.6.4-2.3.5-3"/><path d="M2 12a10 10 0 0 1 18-6"/><path d="M21.8 16c.2-2 .1-5.4 0-6"/><path d="M5 19.5C5.5 18 6 15 6 12a6 6 0 0 1 .3-2"/><path d="M8.7 22c.2-.7.4-1.3.6-2"/><path d="M9 6.8a6 6 0 0 1 9 5.2v2"/>',
  key: '<circle cx="7.6" cy="15.6" r="4.4"/><path d="m10.8 12.4 8.8-8.8"/><path d="m16 7.2 2.4 2.4"/><path d="m19 4.2 2.2 2.2"/>',
  ticket: '<path d="M3 9V6.4A1.6 1.6 0 0 1 4.6 4.8h14.8A1.6 1.6 0 0 1 21 6.4V9a2.6 2.6 0 0 0 0 6v2.6a1.6 1.6 0 0 1-1.6 1.6H4.6A1.6 1.6 0 0 1 3 17.6V15a2.6 2.6 0 0 0 0-6Z"/><path d="M13.6 5.4V8M13.6 11v2M13.6 16.4v2"/>',
  calendar: '<rect x="3.2" y="5" width="17.6" height="15.8" rx="2.6"/><path d="M8 3v4M16 3v4M3.2 10h17.6"/><path d="m9 15.2 2 2 4-4"/>',
  sliders: '<path d="M4 21v-6.6M4 10.4V3M12 21v-8.4M12 8.6V3M20 21v-4.6M20 12.4V3"/><path d="M1.8 14.4h4.4M9.8 8.6h4.4M17.8 16.4h4.4"/>',
  more: '<rect x="3.2" y="3.2" width="7.4" height="7.4" rx="1.8"/><rect x="13.4" y="3.2" width="7.4" height="7.4" rx="1.8"/><rect x="3.2" y="13.4" width="7.4" height="7.4" rx="1.8"/><rect x="13.4" y="13.4" width="7.4" height="7.4" rx="1.8"/>',
  unlock: '<rect x="4" y="11" width="16" height="10" rx="2.6"/><path d="M8 11V7a4 4 0 0 1 7.5-2"/><path d="M12 15v2.4"/>',
  lock: '<rect x="4" y="11" width="16" height="10" rx="2.6"/><path d="M8 11V7a4 4 0 0 1 8 0v4"/><path d="M12 15v2.4"/>',
  refresh: '<path d="M20.6 12a8.6 8.6 0 1 1-2.5-6.1"/><path d="M20.6 3.4v5.4h-5.4"/>',
  eye: '<path d="M2.4 12s3.6-6.8 9.6-6.8S21.6 12 21.6 12s-3.6 6.8-9.6 6.8S2.4 12 2.4 12Z"/><circle cx="12" cy="12" r="2.8"/>',
  eyeOff: '<path d="M3 3l18 18"/><path d="M10.6 5.2A10.6 10.6 0 0 1 12 5.2c6 0 9.6 6.8 9.6 6.8a17.4 17.4 0 0 1-3 4"/><path d="M6.5 6.7A17 17 0 0 0 2.4 12s3.6 6.8 9.6 6.8a10 10 0 0 0 4-.8"/><path d="M9.9 9.9a2.9 2.9 0 0 0 4.1 4.1"/>',
  wifi: '<path d="M5 12.4a9.9 9.9 0 0 1 14 0"/><path d="M8.4 15.9a5 5 0 0 1 7.2 0"/><path d="M12 19.5h.01"/><path d="M1.8 8.9a14.4 14.4 0 0 1 20.4 0"/>',
  wifiOff: '<path d="M3 3l18 18"/><path d="M8.4 15.9a5 5 0 0 1 7.2 0"/><path d="M12 19.5h.01"/><path d="M5 12.4a9.9 9.9 0 0 1 2.6-1.8"/><path d="M15 9.6a9.9 9.9 0 0 1 4 2.8"/><path d="M1.8 8.9A14.4 14.4 0 0 1 5.5 6"/><path d="M10.4 5.2a14.4 14.4 0 0 1 11.8 3.7"/>',
  shield: '<path d="M12 3 4.2 6v5.8c0 4.5 3.2 7.9 7.8 9.2 4.6-1.3 7.8-4.7 7.8-9.2V6L12 3Z"/><path d="m9 12 2.1 2.1L15.2 10"/>',
  server: '<rect x="3.2" y="4.2" width="17.6" height="6.8" rx="2"/><rect x="3.2" y="13" width="17.6" height="6.8" rx="2"/><path d="M7 7.6h.01M7 16.4h.01"/>',
  trash: '<path d="M3.6 6.4h16.8"/><path d="M8.4 6.4V4.2h7.2v2.2"/><path d="M18.6 6.4 17.8 20a1.4 1.4 0 0 1-1.4 1.3H7.6A1.4 1.4 0 0 1 6.2 20L5.4 6.4"/><path d="M10 10.6v6M14 10.6v6"/>',
  plus: '<path d="M12 5v14M5 12h14"/>',
  search: '<circle cx="11" cy="11" r="7"/><path d="m20.2 20.2-3.6-3.6"/>',
  x: '<path d="M6 6l12 12M18 6 6 18"/>',
  check: '<path d="m5 12.4 4.6 4.6L19 7.2"/>',
  chevron: '<path d="m9 5.8 6.2 6.2L9 18.2"/>',
  arrowRight: '<path d="M4.5 12h15"/><path d="m13.5 6 6 6-6 6"/>',
  alert: '<path d="M12 3.2 2.4 20h19.2L12 3.2Z"/><path d="M12 9.6v5M12 17.4h.01"/>',
  info: '<circle cx="12" cy="12" r="9"/><path d="M12 11v5.2M12 7.6h.01"/>',
  clock: '<circle cx="12" cy="12" r="8.8"/><path d="M12 7v5.2l3.2 1.9"/>',
  logout: '<path d="M9.4 20.8H5.2A2.2 2.2 0 0 1 3 18.6V5.4a2.2 2.2 0 0 1 2.2-2.2h4.2"/><path d="m15.6 16.6 4.6-4.6-4.6-4.6"/><path d="M20.2 12H9.4"/>',
  edit: '<path d="M12 20h8.4"/><path d="M16.4 3.6a2.1 2.1 0 0 1 3 3L8 18l-4 1 1-4Z"/>',
  phone: '<rect x="6.4" y="2.6" width="11.2" height="18.8" rx="2.6"/><path d="M10.6 18.2h2.8"/>',
  loader: '<path d="M12 3v4M12 17v4M3 12h4M17 12h4M5.6 5.6l2.8 2.8M15.6 15.6l2.8 2.8M18.4 5.6l-2.8 2.8M8.4 15.6l-2.8 2.8"/>',
  chevronDown: '<path d="m6 9.4 6 6 6-6"/>',
};

/**
 * @param {keyof typeof ICON_PATHS | string} name
 * @param {string} cls
 */
export function icon(name, cls = "ico") {
  const path = ICON_PATHS[name] ?? ICON_PATHS.info;
  return `<svg class="${cls}" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.8" stroke-linecap="round" stroke-linejoin="round" aria-hidden="true" focusable="false">${path}</svg>`;
}

/** @param {string} sel */
export const $ = (sel, root = document) => root.querySelector(sel);

/** @param {string} sel */
export const $$ = (sel, root = document) => Array.from(root.querySelectorAll(sel));

const id = (x) => document.getElementById(x);

/** 所有需要操作的节点。缺失会立刻抛错，早暴露比悄悄不响应好。 */
export const els = {
  // 框架与状态
  banner: id("banner"),
  bannerText: id("banner-text"),
  bannerIcon: id("banner-icon"),
  gate: id("gate"),
  shell: id("shell"),
  main: id("main"),
  toc: id("toc"),
  bottomNav: id("bottom-nav"),
  clock: id("clock"),
  sessionLeft: id("session-left"),
  connText: id("conn-text"),
  tocDot: id("toc-dot"),
  tocState: id("toc-state"),
  sideGwDot: id("side-gw-dot"),
  authDot: id("auth-dot"),
  authState: id("auth-state"),
  fwLabel: id("fw-label"),
  topbarNow: id("topbar-now"),
  topbarDate: id("topbar-date"),
  topbarDot: id("topbar-dot"),
  topbarDeviceText: id("topbar-device-text"),
  topbarGwDot: id("topbar-gw-dot"),
  topbarGwText: id("topbar-gw-text"),
  toastArea: id("toast-area"),

  // 登录
  loginForm: id("login-form"),
  loginPwd: id("login-pwd"),
  loginReveal: id("login-reveal"),
  loginBtn: id("login-btn"),
  loginMsg: id("login-msg"),
  loginStatus: id("login-status"),
  loginStatusDot: id("login-status-dot"),
  loginStatusText: id("login-status-text"),
  logoutBtn: id("logout-btn"),
  logoutBtn2: id("logout-btn-2"),

  // 概览
  coverWord: id("cover-word"),
  coverSub: id("cover-sub"),
  coverTime: id("cover-time"),
  hero: id("hero"),
  statePill: id("device-state-pill"),
  statePillDot: id("device-state-dot"),
  statePillText: id("device-state-label"),
  factGateway: id("fact-gateway"),
  ovGatewayDot: id("ov-gateway-dot"),
  ovOnlineDot: id("ov-online-dot"),
  ovAuthDot: id("ov-auth-dot"),
  factAuth: id("fact-auth"),
  factOnline: id("fact-online"),
  ovFw: id("ov-fw"),
  factCards: id("fact-cards"),
  factFps: id("fact-fps"),
  factUsers: id("fact-users"),
  factToday: id("fact-today"),
  factLast: id("fact-last"),
  statTodayHint: id("stat-today-hint"),
  statCardsHint: id("stat-cards-hint"),
  statFpsHint: id("stat-fps-hint"),
  statUsersHint: id("stat-users-hint"),
  todayAttDate: id("today-att-date"),
  todayAttendance: id("today-attendance"),
  overviewAlerts: id("overview-alerts"),
  recentTimeline: id("recent-timeline"),
  unlockBtn: id("unlock-btn"),
  unlockHint: id("unlock-hint"),
  statBtn: id("stat-btn"),
  statBtn2: id("stat-btn-2"),

  // 记录
  formRecords: id("form-records"),
  fMethod: id("f-method"),
  fResult: id("f-result"),
  fUser: id("f-user"),
  fReset: id("f-reset"),
  recordsCount: id("records-count"),
  recordsTimeline: id("records-timeline"),

  // 告警
  alertsSummary: id("alerts-summary"),
  alertsLive: id("alerts-live"),
  alertsDenyCount: id("alerts-deny-count"),
  alertsDenyList: id("alerts-deny-list"),

  // 人员
  formUser: id("form-user"),
  inpUserName: id("inp-user-name"),
  usersCount: id("users-count"),
  userSearch: id("user-search"),
  usersList: id("users-list"),
  userListBtn: id("user-list-btn"),
  userListOut: id("user-list-out"),
  attLoad: id("att-load"),
  attExport: id("att-export"),

  // 密码
  formSetpw: id("form-setpw"),
  inpSetpw: id("inp-setpw"),
  inpSetpwUser: id("inp-setpw-user"),
  pwBindNote: id("pw-bind-note"),
  pwBinding: id("pw-binding"),
  pwBindingDot: id("pw-binding-dot"),
  formSetapw: id("form-setapw"),
  inpSetapw: id("inp-setapw"),
  setapwReveal: id("setapw-reveal"),
  setapwMsg: id("setapw-msg"),
  peekOn: id("peek-on"),
  peekOff: id("peek-off"),
  peekDot: id("peek-dot"),
  peekState: id("peek-state"),
  peekHint: id("peek-hint"),
  peekNote: id("peek-note"),

  // 卡片
  inpCardUser: id("inp-card-user"),
  cardAdd: id("card-add"),
  cardClear: id("card-clear"),
  cardsCount: id("cards-count"),
  cardsList: id("cards-list"),
  cardEnroll: id("card-enroll"),
  cardEnrollCount: id("card-enroll-count"),

  // 指纹
  fpAdd: id("fp-add"),
  fpClear: id("fp-clear"),
  fpsCount: id("fps-count"),
  fpsList: id("fps-list"),
  fpEnroll: id("fp-enroll"),
  fpEnrollCount: id("fp-enroll-count"),

  // 考勤
  inpAttDate: id("inp-att-date"),
  attSummary: id("att-summary"),
  attCaption: id("att-caption"),
  attendanceList: id("attendance-list"),

  // 访客 / 临时密码
  formTemp: id("form-temp"),
  inpTempPw: id("inp-temp-pw"),
  inpTempExp: id("inp-temp-exp"),
  inpTempUses: id("inp-temp-uses"),
  tempRandomBtn: id("temp-random-btn"),
  tempExpQuick: id("temp-exp-quick"),
  tempResult: id("temp-result"),
  tempCount: id("temp-count"),
  tempList: id("temp-list"),
  tempListBtn: id("temp-list-btn"),
  tempClear: id("temp-clear"),

  // 系统设置
  settingsInfo: id("settings-info"),
  settingsSessionNote: id("settings-session-note"),
  stateList: id("state-list"),
  logLevel: id("log-level"),
  logClear: id("log-clear"),
  logView: id("log-view"),

  // 弹窗
  modalRoot: id("modal-root"),
  modalBox: id("modal-box"),
  modalTitle: id("modal-title"),
  modalBody: id("modal-body"),
  modalFoot: id("modal-foot"),
};
