#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Copy the module's ui_hierarchy and chain_params into src/module.json.

The Move UI asks the module for both (get_param), so module.json is not where
the pages come from. But Schwung's chain host types a SYNTH's parameters from
module.json: parse_chain_params() reads its chain_params, and
parse_child_templates() reads ui_hierarchy for the rack's key template
("t{index}_{key}"). Without them a per-drum key such as t2_pitch is unknown to
scenes (morph), automation lanes, p-locks and LFOs.

The source of truth stays the module: this takes what it serves (the dump
tests/module_test.c writes) and --check fails when module.json has drifted.

  gen_module_json.py build/test/contract.json            rewrite src/module.json
  gen_module_json.py build/test/contract.json --check    exit 1 if it is stale
"""
import json
import sys

MODULE_JSON = "src/module.json"


def render(doc):
    """Indented JSON, one chain_params entry per line (diffs stay readable)."""
    caps = doc["capabilities"]
    params = caps.pop("chain_params")
    text = json.dumps(doc, indent=2, ensure_ascii=False)
    caps["chain_params"] = params
    lines = ",\n".join("      " + json.dumps(p, ensure_ascii=False, separators=(",", ":")) for p in params)
    # chain_params goes last in capabilities: put it before the closing brace of that object
    head, tail = text.rsplit("\n  }\n}", 1)
    assert tail == "", "capabilities must be the last member of module.json"
    return head + ',\n    "chain_params": [\n' + lines + "\n    ]\n  }\n}\n"


def main():
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    contract = json.load(open(sys.argv[1]))
    check = "--check" in sys.argv[2:]
    current = open(MODULE_JSON).read()
    doc = json.loads(current)
    caps = doc["capabilities"]
    caps.pop("chain_params", None)
    caps["ui_hierarchy"] = contract["hierarchy"]
    caps["chain_params"] = contract["chainParams"]
    out = render(doc)
    if len(out.encode()) > 65536:
        sys.exit("module.json would be %d bytes: Schwung's chain reads at most 65536" % len(out.encode()))
    if check:
        if out != current:
            sys.exit("src/module.json is stale: run scripts/gen_module_json.py build/test/contract.json")
        print("module.json: ui_hierarchy and chain_params match the module")
        return
    if out != current:
        open(MODULE_JSON, "w").write(out)
    print("module.json: %d bytes, %d chain_params" % (len(out.encode()), len(contract["chainParams"])))


if __name__ == "__main__":
    main()
