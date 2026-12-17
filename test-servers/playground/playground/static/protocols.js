// What the form offers for each protocol, and the request it makes.

// The worker refuses times with fractions of a second.
const wholeSecond = (time) => `${new Date(time).toISOString().slice(0, 19)}Z`;

// `kinds` are the events the form can send, with `value` as the default.
// `presets` are [label, kind, value].
// `body` makes the request from {value, start, length}, with times in seconds.
export const PROTOCOLS = {
  openadr2b: {
    name: "OpenADR 2.0b",
    cancel: "Cancel",
    hint: "The VEN answers with opt in or opt out.",
    kinds: {
      simple: {
        label: "SIMPLE level",
        unit: "(0 to 3)",
        value: 2,
        min: 0,
        max: 3,
        step: 1,
        signal: { name: "SIMPLE", type: "level" },
      },
      price: {
        label: "Price",
        unit: "per kWh",
        value: 0.45,
        signal: {
          name: "ELECTRICITY_PRICE",
          type: "price",
          measurement: { name: "currencyPerKWh", unit: "USD", scale: "none" },
        },
      },
    },
    presets: [
      ["Shed load, level 2", "simple", 2],
      ["Back to normal, level 0", "simple", 0],
      ["Price it will refuse", "price", 0.45],
    ],
    body: (ven, kind, { value, start, length }) => ({
      start_in_seconds: start,
      signals: [
        { ...kind.signal, intervals: [{ duration_seconds: length, value }] },
      ],
    }),
  },

  openadr3: {
    name: "OpenADR 3",
    cancel: "Delete",
    hint: "OpenADR 3 has no answer to an event, so nothing comes back.",
    kinds: {
      export: {
        label: "Export limit",
        unit: "kW",
        value: 1.5,
        min: 0,
        type: "EXPORT_CAPACITY_LIMIT",
        descriptor: { units: "KW" },
      },
      import: {
        label: "Import limit",
        unit: "kW",
        value: 3,
        min: 0,
        type: "IMPORT_CAPACITY_LIMIT",
        descriptor: { units: "KW" },
      },
      simple: {
        label: "SIMPLE level",
        unit: "(0 to 3)",
        value: 2,
        min: 0,
        max: 3,
        step: 1,
        type: "SIMPLE",
      },
      price: {
        label: "Price",
        unit: "per kWh",
        value: 0.45,
        type: "PRICE",
        descriptor: { units: "KWH", currency: "USD" },
      },
    },
    presets: [
      ["Cap export at 1.5 kW", "export", 1.5],
      ["Cap import at 3 kW", "import", 3],
      ["Price it will refuse", "price", 0.45],
    ],
    body: (ven, { type, descriptor }, { value, start, length }) => ({
      programID: ven.context.program_id,
      targets: [{ type: "VEN_NAME", values: [ven.name] }],
      ...(descriptor && {
        payloadDescriptors: [
          {
            objectType: "EVENT_PAYLOAD_DESCRIPTOR",
            payloadType: type,
            ...descriptor,
          },
        ],
      }),
      intervalPeriod: {
        start: wholeSecond(Date.now() + start * 1000),
        duration: `PT${length}S`,
      },
      intervals: [{ id: 0, payloads: [{ type, values: [value] }] }],
    }),
  },

  csipaus: {
    name: "CSIP-AUS",
    cancel: "Cancel",
    hint: "The VEN cannot refuse a control. It says when it was received, started and finished.",
    kinds: {
      export: {
        label: "Export limit",
        unit: "W",
        value: 1500,
        min: 0,
        step: 1,
        base: (value) => ({ opModExpLimW: value }),
      },
      import: {
        label: "Import limit",
        unit: "W",
        value: 3000,
        min: 0,
        step: 1,
        base: (value) => ({ opModImpLimW: value }),
      },
      disconnect: {
        label: "Disconnect",
        base: () => ({ opModConnect: false }),
      },
    },
    presets: [
      ["Cap export at 1500 W", "export", 1500],
      ["No export", "export", 0],
      ["Disconnect", "disconnect"],
    ],
    body: (ven, kind, { value, start, length }) => ({
      start_in_seconds: start,
      duration_seconds: length,
      base: kind.base(value),
    }),
  },
};
