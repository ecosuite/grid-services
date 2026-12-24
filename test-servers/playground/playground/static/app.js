// The page's state, and what its controls do.

import { fill, flash, ripple, travel } from "./motion.js";
import { PROTOCOLS } from "./protocols.js";
import {
  emptyRow,
  eventKey,
  eventRows,
  lastPoll,
  logLine,
  note,
  request,
  serverRow,
  venRow,
} from "./render.js";

const REFRESH_MS = 1000;
// How much of the activity to show at first.
const RECENT = 8;

const $ = (id) => document.getElementById(id);

// What the playground last said.
let state = { servers: [], vens: [], events: [], activity: [] };
let picked = null; // The VEN's name.
let open = null; // The event's key.
let trouble = null; // {event, message}, from a button in an event's details.
let showAllActivity = false;
let sending = false;
const busy = {}; // What is being done to a VEN, by name.
const polls = {}; // When each VEN last polled, by name, in ms since 1970.
let fresh = { vens: new Set(), events: new Set(), activity: new Set() };
// What some cells said, to light them up when it changes.
const said = { vens: new Map(), rows: new Map() };

const currentVen = () => state.vens.find((ven) => ven.name === picked);
const isUp = (protocol) =>
  state.servers.find((server) => server.protocol === protocol)?.up;

// The API

async function api(method, path, body) {
  const response = await fetch(`/api${path}`, {
    method,
    headers: { "Content-Type": "application/json" },
    body: JSON.stringify(body),
  });
  const text = await response.text();
  let data = null;
  try {
    data = text ? JSON.parse(text) : null;
  } catch {
    // Not from the playground. The status is enough.
  }
  if (!response.ok)
    throw new Error(data?.error || `${method} ${path}: ${response.status}`);
  return data;
}

const venPath = (name, rest = "") => `/vens/${encodeURIComponent(name)}${rest}`;

// Drawing

// Replaces an element's content only if it changed, and keeps the focus.
const drawn = {};
function put(id, html) {
  if (drawn[id] === html) return;
  const box = $(id);
  const focused = box.contains(document.activeElement)
    ? document.activeElement.id
    : "";
  box.innerHTML = html;
  drawn[id] = html;
  if (focused) $(focused)?.focus();
}

// Shows a problem, or hides the last one.
function say(id, message) {
  $(id).textContent = message ?? "";
  $(id).hidden = !message;
}

function draw() {
  put("server-rows", state.servers.map(serverRow).join(""));
  drawVens();
  drawEvents();
  drawActivity();
  $("send-button").disabled = sending || !currentVen()?.send_path;
  drawArrow();
  setTimers();
}

function drawVens() {
  const rows = state.vens.map((ven, i) =>
    venRow(ven, i, { picked: ven.name === picked, busy: busy[ven.name] }),
  );
  put("vens", rows.join("") || emptyRow("No VENs yet. Connect one below."));
  // The status, the third cell.
  lightUp("vens", "ven", fresh.vens, (row) => [row.cells[2]]);
  // These change every second, so they are kept out of the rows.
  state.vens.forEach((ven, i) => {
    $(`poll-${i}`).textContent = lastPoll(ven);
  });
}

function drawEvents() {
  const onlyPicked = $("only").checked;
  const rows = state.events
    .filter((event) => !onlyPicked || event.ven === picked)
    .map((event) => {
      const key = eventKey(event);
      const { protocol } = state.vens.find((ven) => ven.name === event.ven);
      return eventRows(event, {
        protocol,
        up: isUp(protocol),
        open: key === open,
        trouble: trouble?.event === key ? trouble.message : null,
      });
    });
  put("rows", rows.join("") || emptyRow("No events yet."));
  // What the worker understood, what came back and the state.
  lightUp("rows", "event", fresh.events, (row) => [...row.cells].slice(2));
}

function drawActivity() {
  const lines = showAllActivity
    ? state.activity
    : state.activity.slice(0, RECENT);
  put("log", lines.map(logLine).join(""));
  for (const line of $("log").children) {
    if (fresh.activity.has(line.dataset.id)) flash(line);
  }
  fresh.activity.clear();
  $("more").hidden = state.activity.length <= RECENT;
  $("more").textContent = showAllActivity
    ? "Show fewer"
    : `Show all ${state.activity.length}`;
}

// Lights up the rows in `fresh`, and the cells of other rows whose text
// changed. Each row has its key in data-`key`. Only rows with more than one
// cell count, so not an event's details.
function lightUp(id, key, fresh, cellsOf) {
  for (const row of $(id).rows) {
    const name = row.dataset[key];
    if (!name || row.cells.length < 2) continue;
    const cells = cellsOf(row);
    const texts = cells.map((cell) => cell.textContent);
    const before = said[id].get(name);
    if (fresh.has(name)) [...row.cells].forEach(flash);
    else if (before)
      cells.forEach((cell, i) => texts[i] !== before[i] && flash(cell));
    said[id].set(name, texts);
  }
  fresh.clear();
}

// Sets the bars going: each event's time, and each VEN's time to its next
// poll. A poll that just happened sends a ring out from the VEN.
function setTimers() {
  for (const bar of document.querySelectorAll("[data-from]")) {
    fill(bar, Number(bar.dataset.from), Number(bar.dataset.to));
  }
  for (const bar of document.querySelectorAll("[data-poll]")) {
    const poll = polls[bar.dataset.poll];
    bar.parentElement.hidden = !poll?.every;
    if (poll?.every) fill(bar, poll.at, poll.at + poll.every * 1000);
  }
  for (const row of $("vens").rows) {
    const poll = polls[row.dataset.ven];
    if (!poll?.new) continue;
    ripple(row.querySelector(".beat"));
    poll.new = false;
  }
}

// What changed since the last refresh: new VENs, events and activity, and
// polls. Nothing is new on the first.
function notice(next) {
  const first = !state.servers.length;
  const keys = (list, keyOf) => new Set(list.map(keyOf));
  const added = (list, before, keyOf) =>
    new Set(first ? [] : list.map(keyOf).filter((key) => !before.has(key)));
  fresh = {
    vens: added(
      next.vens,
      keys(state.vens, (ven) => ven.name),
      (ven) => ven.name,
    ),
    events: added(next.events, keys(state.events, eventKey), eventKey),
    activity: added(
      next.activity,
      keys(state.activity, (line) => String(line.id)),
      (line) => String(line.id),
    ),
  };
  for (const ven of next.vens) {
    if (ven.polled_seconds_ago === null) continue;
    const at = Date.now() - ven.polled_seconds_ago * 1000;
    const poll = polls[ven.name];
    // The time moves a little with each answer, so only a jump is a new poll.
    if (!poll || at > poll.at + 1000) {
      polls[ven.name] = { at, every: ven.poll_seconds, new: Boolean(poll) };
    } else {
      poll.every = ven.poll_seconds;
    }
  }
}

// A hand-drawn arrow up the left margin, from the form to the picked VEN.
function drawArrow() {
  const [shaft, head] = $("arrow").querySelectorAll("path");
  const row = $("vens").querySelector(".on");
  if (!row) {
    shaft.setAttribute("d", "");
    head.setAttribute("d", "");
    return;
  }
  const top = $("arrow").getBoundingClientRect().top;
  const middle = (element) => {
    const box = element.getBoundingClientRect();
    return box.top + box.height / 2 - top;
  };
  const from = middle($("send-title"));
  const to = middle(row);
  const gap = from - to;
  shaft.setAttribute(
    "d",
    `M38 ${from + 1}
     C27 ${from + 5} 15 ${from - 3} 11 ${from - gap * 0.22}
     S15 ${from - gap * 0.45} 11 ${from - gap * 0.6}
     S8 ${to + 5} 39 ${to}`,
  );
  head.setAttribute(
    "d",
    `M29 ${to - 7} Q35 ${to - 4} 39.5 ${to} Q34 ${to + 3} 31 ${to + 9}`,
  );
}

// The form

function requestBody() {
  const ven = currentVen();
  const { kinds, body } = PROTOCOLS[ven.protocol];
  return body(ven, kinds[$("kind").value], {
    value: Number($("value").value),
    start: Number($("start").value),
    length: Number($("length").value),
  });
}

function preview() {
  const ven = currentVen();
  if (!ven) return;
  if (ven.send_path) {
    const sent = { method: "POST", path: ven.send_path, body: requestBody() };
    put("request", request(sent, ven.protocol));
  } else {
    const up = isUp(ven.protocol);
    put(
      "request",
      note(
        up ? "It has to register first." : "The test server is not answering.",
      ),
    );
  }
}

function setKind(id, value) {
  const kind = PROTOCOLS[currentVen().protocol].kinds[id];
  const input = $("value");
  $("kind").value = id;
  $("value-box").hidden = kind.value === undefined;
  input.min = kind.min ?? "";
  input.max = kind.max ?? "";
  input.step = kind.step ?? "any";
  input.value = value ?? kind.value ?? 0;
  $("unit").textContent = kind.unit ?? "";
  preview();
}

function pick(name) {
  picked = name;
  const ven = currentVen();
  $("sending").hidden = !ven;
  say("send-error");
  if (ven) {
    const { kinds, presets, hint } = PROTOCOLS[ven.protocol];
    $("to").textContent = ven.name;
    $("hint").textContent = hint;
    $("presets").innerHTML = presets
      .map(
        ([label], i) =>
          `<button type="button" data-preset="${i}">${label}</button>`,
      )
      .join(" ");
    $("kind").innerHTML = Object.entries(kinds)
      .map(([id, { label }]) => `<option value="${id}">${label}</option>`)
      .join("");
    setKind(Object.keys(kinds)[0]);
  }
  draw();
}

// Refreshing

let lastAsked = 0;
let lastShown = 0;

async function refresh() {
  const turn = ++lastAsked;
  try {
    const next = await api("GET", "/state");
    // Answers can arrive out of order.
    if (turn < lastShown) return;
    lastShown = turn;
    // A VEN disappears for a moment while it is reset. Keep its row.
    state.vens.forEach((ven, i) => {
      if (busy[ven.name] && !next.vens.some(({ name }) => name === ven.name)) {
        next.vens.splice(i, 0, ven);
      }
    });
    notice(next);
    state = next;
    say("offline");
    if (currentVen()) {
      draw();
      preview();
    } else {
      pick(state.vens[0]?.name ?? null);
    }
  } catch (problem) {
    const unreachable = problem instanceof TypeError;
    say(
      "offline",
      unreachable
        ? "The playground is not answering. Is it still running?"
        : problem.message,
    );
  }
}

async function keepRefreshing() {
  await refresh();
  setTimeout(keepRefreshing, REFRESH_MS);
}

// Controls

async function changeVen(name, doing, method, path) {
  busy[name] = doing;
  say("connect-error");
  draw();
  try {
    await api(method, path);
  } catch (problem) {
    say("connect-error", problem.message);
  }
  delete busy[name];
  await refresh();
}

$("vens").onclick = ({ target }) => {
  const name = target.closest("[data-ven]")?.dataset.ven;
  const button = target.closest("[data-do]");
  if (!name || button?.disabled) return;
  if (button?.dataset.do === "reset") {
    changeVen(name, "resetting", "POST", venPath(name, "/reset"));
  } else if (button?.dataset.do === "remove") {
    changeVen(name, "removing", "DELETE", venPath(name));
  } else if (name !== picked) {
    pick(name);
  }
};

$("connect").onsubmit = async (submit) => {
  submit.preventDefault();
  const button = $("connect-button");
  if (button.disabled) return;
  const name = $("new-name").value.trim();
  button.disabled = true;
  say("connect-error");
  try {
    await api("POST", "/vens", { name, protocol: $("new-protocol").value });
    $("new-name").value = "";
    await refresh();
    pick(name);
  } catch (problem) {
    say("connect-error", problem.message);
  }
  button.disabled = false;
};

$("presets").onclick = ({ target }) => {
  const button = target.closest("[data-preset]");
  if (!button) return;
  const [, kind, value] =
    PROTOCOLS[currentVen().protocol].presets[button.dataset.preset];
  setKind(kind, value);
};

$("kind").onchange = () => setKind($("kind").value);
$("send").oninput = preview;

$("send").onsubmit = async (submit) => {
  submit.preventDefault();
  if (sending) return;
  sending = true;
  say("send-error");
  draw();
  // The event on its way, up the arrow to the VEN.
  travel($("arrow").querySelector("circle"), $("arrow").querySelector("path"));
  try {
    await api("POST", venPath(picked, "/events"), requestBody());
    open = null;
  } catch (problem) {
    say("send-error", problem.message);
  }
  sending = false;
  await refresh();
};

$("rows").onclick = async (click) => {
  const { target } = click;
  const key = target.closest("[data-event]")?.dataset.event;
  const event = state.events.find((other) => eventKey(other) === key);
  if (!event || target.closest(".code")) return;

  const site = target.closest("[data-site]");
  if (!site && !target.closest("[data-stop]")) {
    open = open === key ? null : key;
    draw();
    return;
  }

  // A double click would also press whatever replaced the button.
  if (click.detail > 1) return;
  const path = venPath(event.ven, `/events/${encodeURIComponent(event.id)}`);
  trouble = null;
  try {
    if (site) await api("POST", `${path}/site`, { did: site.dataset.site });
    else await api("POST", `${path}/cancel`);
    await refresh();
  } catch (problem) {
    trouble = { event: key, message: problem.message };
    draw();
  }
};

$("only").onchange = draw;
$("more").onclick = () => {
  showAllActivity = !showAllActivity;
  draw();
};
addEventListener("resize", drawArrow);

$("new-protocol").innerHTML = Object.entries(PROTOCOLS)
  .map(([id, { name }]) => `<option value="${id}">${name}</option>`)
  .join("");
keepRefreshing();
