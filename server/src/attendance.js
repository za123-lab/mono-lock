// 考勤以网关所在时区的自然日和分钟为准。事件时间保留毫秒，判断时不舍入。
export const DEFAULT_RULE = Object.freeze({
  inStart: "08:30", inEnd: "09:00", outStart: "17:30", outEnd: "18:00",
});
const two = (n) => String(n).padStart(2, "0");

export function dateKey(ts = Date.now()) {
  const d = new Date(ts);
  return `${d.getFullYear()}-${two(d.getMonth()+1)}-${two(d.getDate())}`;
}

export function validDay(day) {
  return typeof day === "string" && /^\d{4}-\d\d-\d\d$/.test(day)
    && dateKey(day + "T12:00:00") === day;
}

export function validRule(rule) {
  return !!rule && Object.keys(rule).length === 4 && Object.keys(DEFAULT_RULE).every((k) =>
    typeof rule[k] === "string" && /^(?:[01]\d|2[0-3]):[0-5]\d$/.test(rule[k]))
    && rule.inStart <= rule.inEnd && rule.inEnd < rule.outStart && rule.outStart <= rule.outEnd;
}

export function ruleFor(history, day) {
  const effective = Object.keys(history).filter((d) => d <= day).sort().at(-1);
  return history[effective] ?? DEFAULT_RULE;
}

export function isPunch(r) {
  return r?.kind === "UNLOCK" && r.method === "F" && r.result === "ok"
    && r.timeStatus === "ok" && r.timeTrusted !== false && Number.isSafeInteger(r.ts)
    && r.ts > 0 && r.ts <= Date.now() + 300000 && Number.isFinite(new Date(r.ts).getTime())
    && Number.isSafeInteger(r.eventId) && r.eventId > 0 && !!r.deviceId;
}

function clock(ts) {
  const d = new Date(ts);
  return [d.getHours(),d.getMinutes(),d.getSeconds()].map(two).join(":");
}

export function describeDay(entry, rule, date, today) {
  const inText = clock(entry.in);
  const outText = entry.out == null ? "" : clock(entry.out);
  const start = inText.slice(0,5);
  const end = outText.slice(0,5);
  return {
    in: entry.in, out: entry.out, inText, outText,
    inStatus: start < rule.inStart ? "早到" : start > rule.inEnd ? "迟到" : "正常",
    outStatus: !end ? (date < today ? "缺下班卡" : "待签退")
      : end < rule.outStart ? "早退" : end > rule.outEnd ? "加班" : "正常",
    minutes: end ? Math.floor((entry.out - entry.in) / 60000) : null,
  };
}
