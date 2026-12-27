// DOM 引用与章节表。集中在这里，改 id 只改一处（app.js 只管逻辑与渲染）。

/** 章节表：顺序即目录顺序（01~09）。 */
export const CHAPTERS = Object.freeze([
  { id: "overview", label: "概览" },
  { id: "unlock", label: "开锁" },
  { id: "password", label: "密码" },
  { id: "cards", label: "卡片" },
  { id: "finger", label: "指纹" },
  { id: "records", label: "记录" },
  { id: "log", label: "日志" },
  { id: "users", label: "用户与考勤" },
  { id: "temp", label: "临时密码" },
]);

/** @param {string} sel */
export const $ = (sel, root = document) => root.querySelector(sel);

/** @param {string} sel */
export const $$ = (sel, root = document) => Array.from(root.querySelectorAll(sel));

const id = (x) => document.getElementById(x);

/** 所有需要操作的节点。缺失会立刻抛错，早暴露比悄悄不响应好。 */
export const els = {
  // 框架
  banner: id("banner"),
  bannerText: id("banner-text"),
  gate: id("gate"),
  shell: id("shell"),
  main: id("main"),
  toc: id("toc"),
  progress: id("chapter-progress"),
  clock: id("clock"),
  sessionLeft: id("session-left"),
  connText: id("conn-text"),
  tocDot: id("toc-dot"),
  tocState: id("toc-state"),
  authDot: id("auth-dot"),
  authState: id("auth-state"),
  fwLabel: id("fw-label"),
  toastArea: id("toast-area"),

  // 登录
  loginForm: id("login-form"),
  loginPwd: id("login-pwd"),
  loginBtn: id("login-btn"),
  loginMsg: id("login-msg"),
  logoutBtn: id("logout-btn"),

  // 封面
  coverWord: id("cover-word"),
  coverSub: id("cover-sub"),
  coverTime: id("cover-time"),
  factGateway: id("fact-gateway"),
  ovGatewayDot: id("ov-gateway-dot"),
  ovOnlineDot: id("ov-online-dot"),
  ovAuthDot: id("ov-auth-dot"),
  factAuth: id("fact-auth"),
  factOnline: id("fact-online"),
  factCards: id("fact-cards"),
  factFps: id("fact-fps"),
  factToday: id("fact-today"),
  factLast: id("fact-last"),
  todayAttendance: id("today-attendance"),

  // 开锁
  unlockBtn: id("unlock-btn"),
  unlockBtn2: id("unlock-btn-2"),
  statBtn: id("stat-btn"),
  statBtn2: id("stat-btn-2"),
  stateList: id("state-list"),
  recentTimeline: id("recent-timeline"),

  // 密码
  formSetpw: id("form-setpw"),
  inpSetpw: id("inp-setpw"),
  inpSetpwUser: id("inp-setpw-user"),
  pwBindNote: id("pw-bind-note"),
  pinCapNote: id("pin-cap-note"),
  formSetapw: id("form-setapw"),
  inpSetapw: id("inp-setapw"),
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

  // 指纹
  fpAdd: id("fp-add"),
  fpClear: id("fp-clear"),
  fpsCount: id("fps-count"),
  fpsList: id("fps-list"),

  // 记录
  formRecords: id("form-records"),
  fMethod: id("f-method"),
  fResult: id("f-result"),
  fUser: id("f-user"),
  fReset: id("f-reset"),
  recordsCount: id("records-count"),
  recordsTimeline: id("records-timeline"),

  // 日志
  logLevel: id("log-level"),
  logClear: id("log-clear"),
  logView: id("log-view"),

  // 用户与考勤
  formUser: id("form-user"),
  inpUserName: id("inp-user-name"),
  usersList: id("users-list"),
  inpAttDate: id("inp-att-date"),
  attLoad: id("att-load"),
  attExport: id("att-export"),
  attendanceList: id("attendance-list"),
  userListBtn: id("user-list-btn"),
  userListOut: id("user-list-out"),

  // 临时密码
  formTemp: id("form-temp"),
  inpTempPw: id("inp-temp-pw"),
  inpTempExp: id("inp-temp-exp"),
  inpTempUses: id("inp-temp-uses"),
  tempCount: id("temp-count"),
  tempList: id("temp-list"),
  tempListBtn: id("temp-list-btn"),
  tempClear: id("temp-clear"),
  tempCapNote: id("temp-cap-note"),
};
