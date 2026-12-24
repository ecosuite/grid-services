// Turns the playground's state into HTML.

import { PROTOCOLS } from "./protocols.js";

// The style and wording of each connection health.
const HEALTH = {
  healthy: ["good", "registered"],
  unregistered: ["note", "registering"],
  degraded: ["bad", "having trouble"],
  error: ["bad", "stopped"],
  invalid_config: ["bad", "stopped"],
  disabled: ["dim", "disabled"],
  worker_down: ["bad", "no worker running"],
};

const esc = (text) =>
  String(text ?? "").replace(/[&<>"']/g, (c) => `&#${c.charCodeAt(0)};`);
const clock = (time) =>
  new Date(time).toLocaleTimeString([], { hour12: false });

export const note = (text) => `<span class="note">${text}</span>`;
export const emptyRow = (text) => `<tr><td colspan="5">${note(text)}</td></tr>`;

// An OpenADR 3 event can be for several VENs, so its id alone is not enough.
export const eventKey = (event) => `${event.ven}/${event.id}`;

// JSON

// Writes a value as coloured JSON, with short objects and lists on one line.
function json(value, indent = "") {
  if (value === null || typeof value !== "object") {
    const style = typeof value === "string" ? "str" : "num";
    return `<span class="${style}">${esc(JSON.stringify(value))}</span>`;
  }

  const isList = Array.isArray(value);
  const [start, end] = isList ? "[]" : "{}";
  const inner = `${indent}  `;
  const items = Object.entries(value).map(([name, item]) => {
    const key = `<span class="key">${esc(JSON.stringify(name))}</span>: `;
    return (isList ? "" : key) + json(item, inner);
  });

  // The outermost object is always spread out.
  if (indent && JSON.stringify(value).length <= 64) {
    return start + items.join(", ") + end;
  }
  return `${start}\n${inner}${items.join(`,\n${inner}`)}\n${indent}${end}`;
}

// The points of a 16-pointed star.
const STAR = Array.from({ length: 32 }, (_, i) => {
  const radius = i % 2 ? 40 : 49;
  const angle = (i * Math.PI) / 16;
  const x = 50 + radius * Math.sin(angle);
  const y = 50 - radius * Math.cos(angle);
  return `${x.toFixed(1)},${y.toFixed(1)}`;
}).join(" ");

function sticker(protocol) {
  return `<span class="sticker">
    <svg class="${protocol}" viewBox="0 0 100 100" aria-hidden="true"><polygon points="${STAR}"/></svg>
    <b>${PROTOCOLS[protocol].name.replace(" ", "<br>")}!</b>
  </span>`;
}

function code(heading, body, protocol) {
  return `<div class="code">
    <div>${heading}</div>
    ${sticker(protocol)}
    <pre>${json(body)}</pre>
  </div>`;
}

export function request({ method, path, body }, protocol) {
  return code(`<b>${esc(method)}</b> ${esc(path)}`, body, protocol);
}

// Servers, VENs and activity

export function serverRow(server) {
  return `<tr>
    <td><a href="${esc(server.page)}">${esc(server.title)}</a></td>
    <td class="${server.up ? "good" : "bad"}">${server.up ? "up" : "down"}</td>
  </tr>`;
}

function venStatus(ven, busy) {
  if (busy) return note(busy);
  const [style, text] = HEALTH[ven.health] ?? ["", ven.health];
  let status = `<span class="${style}">${esc(text)}</span>`;
  if (ven.problem) {
    status += `<br><small class="bad">${esc(ven.problem)}</small>`;
    if (ven.health === "error")
      status += `<br><small>${note("Reset it to start again.")}</small>`;
  }
  return status;
}

// `busy` says what is being done to the VEN, if anything.
export function venRow(ven, index, { picked, busy }) {
  const name = esc(ven.name);
  const action = (id, label) =>
    `<button class="link" id="${id}-${index}" data-do="${id}" aria-label="${id} ${name}"
      ${busy ? "disabled" : ""}>${label}</button>`;
  return `<tr data-ven="${name}" class="${picked ? "on" : ""}">
    <td><button class="link" id="ven-${index}" aria-pressed="${picked}">${name}</button></td>
    <td>${PROTOCOLS[ven.protocol].name}</td>
    <td>${venStatus(ven, busy)}</td>
    <td><span class="beat" aria-hidden="true"></span><span id="poll-${index}"></span>${pollTimer(ven.name)}</td>
    <td>${action("reset", "Reset")} ${action("remove", "Remove")}</td>
  </tr>`;
}

export function lastPoll(ven) {
  if (ven.polled_seconds_ago === null) return "not yet";
  const ago = `${Math.max(0, Math.round(ven.polled_seconds_ago))} s ago`;
  return ven.poll_seconds ? `${ago}, every ${ven.poll_seconds} s` : ago;
}

export function logLine({ id, at, ven, message }) {
  return `<li data-id="${esc(id)}"><span class="dim">${clock(at)}</span> <b>${esc(ven)}</b> ${esc(message)}</li>`;
}

// Timers, which app.js sets going

// Fills up until the VEN's next poll. It stays hidden if the poll interval is
// not known.
const pollTimer = (ven) =>
  `<span class="timer" aria-hidden="true" hidden><i data-poll="${esc(ven)}"></i></span>`;

// An event's time, from when it was sent: waiting to start, then running.
function timeline(event) {
  const live = event.state === "upcoming" || event.state === "active";
  if (!live || !event.end) return "";
  const start = Date.parse(event.start);
  const end = Date.parse(event.end);
  const sent = Math.min(Date.parse(event.sent_at), start);
  if (!(end > start)) return "";
  const waiting = ((start - sent) / (end - sent)) * 100;
  return `<span class="timeline" aria-hidden="true">
    <span class="waiting" style="width: ${waiting.toFixed(2)}%"><i data-from="${sent}" data-to="${start}"></i></span>
    <span class="running"><i data-from="${start}" data-to="${end}"></i></span>
  </span>`;
}

// Events

function utilitySent(event, open) {
  const key = esc(eventKey(event));
  const text = esc(event.sent || event.understood || "An event");
  const seconds = Math.round(
    (new Date(event.end) - new Date(event.start)) / 1000,
  );
  const length = event.end ? `, for ${seconds} s` : "";
  return `<button class="link" id="event-${key}" aria-expanded="${open}">${text}</button>
    <br><small class="dim">at ${clock(event.sent_at)}${length}</small>`;
}

function workerUnderstood(event) {
  if (event.refused)
    return `<span class="bad">refused: ${esc(event.refused)}</span>`;
  if (!event.understood) {
    if (event.state === "cancelled") return note("cancelled before it polled");
    if (event.state === "finished")
      return note("it was over before the next poll");
    return note("waiting for the next poll") + pollTimer(event.ven);
  }
  if (event.withdrawn) return "cancelled";
  if (event.state === "cancelled")
    return note("waiting to hear it was cancelled");
  const end = event.end ? `to ${clock(event.end)}` : "until cancelled";
  return `${esc(event.understood)}<br><small class="dim">${clock(event.start)} ${end}</small>`;
}

function cameBack(event, { protocol, up }) {
  if (protocol === "openadr3") return note("this protocol has no answer");
  if (!event.sent) {
    return note(
      up
        ? "the test server does not list it"
        : "the test server is not answering",
    );
  }
  if (!event.answers.length) {
    return note(
      event.state === "finished" && !event.understood
        ? "nothing"
        : "nothing yet",
    );
  }
  // Only OpenADR 2.0b has a yes or no.
  const style = (answer) =>
    protocol === "openadr2b" ? (answer.ok ? "good" : "bad") : "";
  return event.answers
    .map(
      (answer) => `<span class="${style(answer)}">${esc(answer.text)}</span>
        <small class="dim">${clock(answer.at)}</small>`,
    )
    .join("<br>");
}

// What the site can do next about a CSIP-AUS event, or null.
function siteStep(event, protocol) {
  if (protocol !== "csipaus" || !event.understood || !event.sent) return null;
  if (event.state === "cancelled" || event.lifecycle === "completed")
    return null;
  if (event.lifecycle === "control") return "finished";
  return event.state === "active" ? "started" : null;
}

function eventSource(event, { protocol, up }) {
  if (event.request) return request(event.request, protocol);
  if (event.native)
    return code("As the test server holds it", event.native, protocol);
  const reason = up
    ? "The test server does not list this event. It restarted, or the event was deleted there or is a default control."
    : "The test server is not answering.";
  return `<p>${note(reason)}</p>`;
}

function eventDetails(event, view) {
  const key = esc(eventKey(event));
  const live = event.state === "upcoming" || event.state === "active";
  const step = siteStep(event, view.protocol);
  let buttons = "";
  if (live && event.sent) {
    buttons += `<button id="stop-${key}" data-stop>${PROTOCOLS[view.protocol].cancel} this event</button>`;
  }
  if (step) {
    buttons += `<button id="site-${key}" data-site="${step}">Site ${step}</button>
      ${note("You are standing in for Ecosuite here, which tells the site what to do.")}`;
  }
  const trouble = view.trouble
    ? `<p class="bad" role="alert">${esc(view.trouble)}</p>`
    : "";
  return `<tr data-event="${key}">
    <td colspan="5">${eventSource(event, view)}<p class="bar">${buttons}</p>${trouble}</td>
  </tr>`;
}

// `view` is {protocol, up, open, trouble}: the VEN's protocol, whether its test
// server is up, whether the details are open, and what went wrong, if anything.
export function eventRows(event, view) {
  const row = `<tr data-event="${esc(eventKey(event))}" class="${view.open ? "on" : ""}">
    <td data-label="Sent to">${esc(event.ven)}</td>
    <td data-label="Utility sent">${utilitySent(event, view.open)}</td>
    <td data-label="Worker understood">${workerUnderstood(event)}</td>
    <td data-label="Came back">${cameBack(event, view)}</td>
    <td data-label="State"><span class="state ${esc(event.state)}">${esc(event.state)}</span>${timeline(event)}</td>
  </tr>`;
  return view.open ? row + eventDetails(event, view) : row;
}
