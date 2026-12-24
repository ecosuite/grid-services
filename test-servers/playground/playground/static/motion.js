// Animations that show what is happening: a change arriving, a poll, an
// event's time passing and an event being sent. They move only transform and
// opacity, and with reduced motion nothing slides or grows.

const reduced = matchMedia("(prefers-reduced-motion: reduce)");

// Lights an element up for a moment, because what it says just changed. Its
// ::after is the light; style.css puts it behind the text.
export function flash(element) {
  element.animate(
    [{ opacity: 1 }, { opacity: 1, offset: 0.25 }, { opacity: 0 }],
    { duration: 2400, easing: "ease-in", pseudoElement: "::after" },
  );
}

// Sends a ring out from an element, for a poll that just happened.
export function ripple(element) {
  if (reduced.matches) {
    element.animate({ opacity: [0.2, 1] }, 600);
    return;
  }
  element.animate(
    { transform: ["scale(1)", "scale(3.2)"], opacity: [0.7, 0] },
    { duration: 900, easing: "ease-out", pseudoElement: "::after" },
  );
}

// Fills a bar from the left, from empty at `from` to full at `to`, in
// milliseconds since 1970. Call it again with the same times on each refresh:
// it only starts again if they change, or if the bar was drawn again.
const filling = new WeakMap();
export function fill(bar, from, to) {
  let run = filling.get(bar);
  if (run?.from !== from || run?.to !== to) {
    run?.animation.cancel();
    const animation = bar.animate(
      { transform: ["scaleX(0)", "scaleX(1)"] },
      { duration: Math.max(1, to - from), fill: "both" },
    );
    run = { from, to, animation };
    filling.set(bar, run);
  } else if (!reduced.matches) {
    return;
  }
  // Before `from` it waits empty, and after `to` it stays full.
  run.animation.currentTime = Date.now() - from;
  // With reduced motion it moves on once a refresh, instead of smoothly.
  if (reduced.matches) run.animation.pause();
}

// Runs a dot along an SVG path, from its start to its end.
export function travel(dot, path) {
  const length = path.getTotalLength();
  if (reduced.matches || !length) return;
  const steps = 24;
  const keyframes = Array.from({ length: steps + 1 }, (_, i) => {
    const { x, y } = path.getPointAtLength((length * i) / steps);
    return { transform: `translate(${x}px, ${y}px)` };
  });
  dot.animate(
    [
      { opacity: 0 },
      { opacity: 1, offset: 0.1 },
      { opacity: 1, offset: 0.9 },
      { opacity: 0 },
    ],
    { duration: 700 },
  );
  dot.animate(keyframes, { duration: 700, easing: "ease-in-out" });
}
