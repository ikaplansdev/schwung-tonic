// Runs Schwung's own contract validator, page planner and voice resolver over the module's contract.
//   node tests/check_contract.mjs <schwung checkout> <contract.json>
import { readFileSync } from "node:fs";
import { resolve } from "node:path";
const [schwung, file] = process.argv.slice(2);
const S = resolve(schwung, "src/shared/param_pages") + "/";
const { validateContract } = await import(S + "validate_contract.mjs");
const { planPages } = await import(S + "page_plan.mjs");
const { voicesOf } = await import(S + "voices.mjs");
const c = JSON.parse(readFileSync(file, "utf8"));
const r = validateContract({ id: "tonic", hierarchy: c.hierarchy, chainParams: c.chainParams });
const bad = r.findings.filter(f => f.level !== "info");
for (const f of r.findings) console.log(`${f.level} (${f.rule}): ${f.message}`);
const plan = planPages({ hierarchy: c.hierarchy, chainParams: c.chainParams });
for (const p of plan.pages || plan)
    console.log(`page [${p.kind}] ${p.title || p.name || ""}: ${(p.keys || p.slots || []).map(k => typeof k === "string" ? k : k && (k.key || k.name)).join(" ")}`);
console.log("voices:", voicesOf(c.hierarchy).map(v => `${v.name}/${v.note}`).join(" "));

// The fine sound knobs (0..1000): Schwung's own knob engine should move them 5 a detent, 1 with Shift.
const { knobStep } = await import(resolve(schwung, "src/shared/knob_engine.mjs"));
const { formatParamValue } = await import(resolve(schwung, "src/shared/param_format.mjs"));
const fine = c.chainParams.filter(p => p.type === "int" && p.max === 1000);
const meta = fine[0] || {};
const coarse = knobStep({ value: 500 }, meta, 1, 0) - 500, shift = knobStep({ value: 500 }, meta, 1, 0, true) - 500;
console.log(`fine knobs: ${fine.length} (${fine.map(p => p.key).join(" ")}); a detent moves ${coarse}, with Shift ${shift}`);
if (fine.length !== 10 || coarse !== 5 || shift !== 1) bad.push("fine knob stepping");

// The knobs in real units: a detent still moves the same share of the range as before (a fine one 5 of its
// 1000 positions, Shift half a position, which the host accumulates; a 0..127 pot at least one position) and
// Schwung prints the unit.
const units = c.chainParams.filter(p => p.unit);
for (const p of units) {
    const npos = p.type === "int" ? 127 : Math.round((p.max - p.min) / p.step), q = (p.max - p.min) / npos;
    const mid = p.type === "int" ? Math.round((p.min + p.max) / 2) : p.min + q * Math.round(npos / 2);
    const d = (knobStep({ value: mid }, p, 1, 0) - mid) / q, f = (knobStep({ value: mid }, p, 1, 0, true) - mid) / q;
    const ok = npos === 1000 ? Math.abs(d - 5) < 1e-6 && Math.abs(f - 0.5) < 1e-6 : d >= 0.5 && f > 0;
    console.log(`  ${p.key.padEnd(8)} ${formatParamValue(p.min, p).padStart(10)} .. ${formatParamValue(p.max, p).padEnd(10)} default ${formatParamValue(p.default, p).padEnd(9)} detent ${d.toFixed(2)} positions, Shift ${f.toFixed(2)}${ok ? "" : "  <- BAD"}`);
    if (!ok) bad.push(`${p.key} stepping`);
}
if (units.length !== 25) bad.push(`expected 25 unit knobs, got ${units.length}`);
process.exit(bad.length ? 1 : 0);
