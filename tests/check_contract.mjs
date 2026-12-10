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
process.exit(bad.length ? 1 : 0);
