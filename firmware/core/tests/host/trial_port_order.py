# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""Hold the trial port's boot to the policy's steps.

The order of the boot's steps is the policy's own code, fw_trial_boot_steps(),
which test_fw_trial runs with a reset after each step. The port hands it its
steps by name in one table, s_steps. This reads the port and fails unless:

- s_steps names drop_staged() as its drop and save_step() as its save, each
  by its field, and nothing else;
- every call of fw_trial_boot_steps() passes s_steps;
- fw_trial_port_init() calls fw_trial_boot_steps() as the statement right
  after fw_trial_boot(), and does no step of its own (no save, no drop, no
  tick, no NV write);
- the tick answers FW_TRIAL_DO_DROP_STAGED with fw_trial_boot_steps() and
  nothing else, so the port has one drop and one handling of its result;
- only drop_staged() drops the staged record: it returns false when
  fw_slot_drop_staged() does and true otherwise, and it saves nothing.

It reads names, so it cannot see a step hidden in another helper.

  trial_port_order.py <fw_trial_port.c>               exit 1 naming each problem
  trial_port_order.py --self-test <fw_trial_port.c>   plant each fault above in the port, and exit 1
                                                      unless every one is found
"""
import re
import sys

TOKENS = re.compile(r'"(?:\\.|[^"\\\n])*"|\'(?:\\.|[^\'\\\n])*\'|//[^\n]*|/\*.*?\*/', re.S)
STEPS_CALL = r"fw_trial_boot_steps\s*\(\s*&\s*s_trial\s*,\s*&\s*s_steps\s*,\s*NULL\s*\)\s*;"


def code_of(text):
    """The C text with string and character literals emptied and comments blanked, in one pass."""
    def blank(m):
        s = m.group(0)
        return s[0] * 2 if s[0] in "\"'" else " "
    return TOKENS.sub(blank, text)


def body(code, name):
    """The braces-and-all body of function @p name, or None."""
    m = re.search(r"\b%s\s*\([^)]*\)\s*\{" % re.escape(name), code)
    if not m:
        return None
    depth, i = 0, m.end() - 1
    for j in range(i, len(code)):
        depth += {"{": 1, "}": -1}.get(code[j], 0)
        if depth == 0:
            return code[i:j + 1]
    return None


def calls(code, fn):
    return re.search(r"\b%s\s*\(" % re.escape(fn), code) is not None


def steps_problems(code):
    m = re.search(r"\bfw_trial_steps_t\s+s_steps\s*=\s*\{([^}]*)\}\s*;", code)
    if not m:
        return ["no fw_trial_steps_t s_steps = {...}"]
    fields = [f.strip() for f in m.group(1).split(",") if f.strip()]
    named = {}
    for f in fields:
        fm = re.fullmatch(r"\.(\w+)\s*=\s*(\w+)", f)
        if not fm:
            return ["s_steps sets %r, not a field by its name" % f]
        named[fm.group(1)] = fm.group(2)
    if named != {"drop_staged": "drop_staged", "save": "save_step"}:
        return ["s_steps is %s, not .drop_staged = drop_staged, .save = save_step" %
                ", ".join(".%s = %s" % kv for kv in named.items())]
    return []


def problems(text):
    code = code_of(text)
    init = body(code, "fw_trial_port_init")
    drop = body(code, "drop_staged")
    tick = body(code, "tick")
    if init is None:
        return ["no fw_trial_port_init()"]
    if drop is None:
        return ["no drop_staged()"]
    if tick is None:
        return ["no tick()"]
    found = steps_problems(code)
    all_calls = len(re.findall(r"\bfw_trial_boot_steps\s*\(", code))
    if all_calls != len(re.findall(STEPS_CALL, code)):
        found.append("fw_trial_boot_steps() is called with something other than (&s_trial, &s_steps, NULL)")
    if not re.search(r"\bfw_trial_boot\s*\([^;]*\)\s*;\s*" + STEPS_CALL, init):
        found.append("fw_trial_port_init() does not call fw_trial_boot_steps() right after fw_trial_boot()")
    for fn in ("save", "save_step", "drop_staged", "tick", "fw_slot_forget_staged", "fw_slot_drop_staged",
               "fw_trial_next", "nvm3_writeData", "nvm3_deleteObject"):
        if calls(init, fn):
            found.append("fw_trial_port_init() calls %s() itself" % fn)
    if not re.search(r"\bcase\s+FW_TRIAL_DO_DROP_STAGED\s*:\s*" + STEPS_CALL + r"\s*break\s*;", tick):
        found.append("the tick answers FW_TRIAL_DO_DROP_STAGED with more than fw_trial_boot_steps()")
    rest = code.replace(drop, "")
    for fn in ("fw_slot_forget_staged", "fw_slot_drop_staged"):
        if calls(rest, fn):
            found.append("%s() is called outside drop_staged()" % fn)
    if calls(drop, "fw_slot_forget_staged") or len(re.findall(r"\bfw_slot_drop_staged\s*\(", drop)) != 1 or \
            not re.search(r"\bif\s*\(\s*!\s*fw_slot_drop_staged\s*\(\s*s_trial\s*\.\s*drop_version\s*\)\s*\)\s*"
                          r"\{[^{}]*\breturn\s+false\s*;\s*\}", drop):
        found.append("drop_staged() does not return false when fw_slot_drop_staged(s_trial.drop_version) does")
    if len(re.findall(r"\breturn\b", drop)) != 2 or not re.search(r"\breturn\s+true\s*;\s*\}$", drop):
        found.append("drop_staged() does not end in return true, its only other return the failure's")
    for fn in ("save", "save_step", "nvm3_writeData"):
        if calls(drop, fn):
            found.append("drop_staged() calls %s()" % fn)
    return found


# Each fault: its name, words of the problem it must raise, and the edits that plant it (each
# old text is in the port once).
FIELDS = "  .drop_staged = drop_staged,\n  .save = save_step,\n"
INIT_STEPS = "  fw_trial_boot_steps(&s_trial, &s_steps, NULL);  // the policy's order, host-tested\n"
TICK_STEPS = "      fw_trial_boot_steps(&s_trial, &s_steps, NULL);  // the boot's drop failed: the same steps again\n"
DROP_IF = "  if (!fw_slot_drop_staged(s_trial.drop_version)) {\n"
DROP_FAILS = """took its trial back\\n",
             (double)FW_MAIN_VERSION);
  }
  return true;
"""
FAULTS = [
    ("the fields swapped", "s_steps is",
     [(FIELDS, "  .drop_staged = save_step,\n  .save = drop_staged,\n")]),
    ("the fields set by position", "not a field by its name", [(FIELDS, "  drop_staged,\n  save_step,\n")]),
    ("a field left out", "s_steps is", [(FIELDS, "  .drop_staged = drop_staged,\n")]),
    ("no table", "no fw_trial_steps_t", [("fw_trial_steps_t s_steps = {", "fw_trial_steps_t s_other = {")]),
    ("an init that passes another table", "something other than",
     [(INIT_STEPS, "  fw_trial_boot_steps(&s_trial, &s_other, NULL);\n")]),
    ("an init that runs no steps", "right after fw_trial_boot()", [(INIT_STEPS, "")]),
    ("an init whose steps are only a comment", "right after fw_trial_boot()", [(INIT_STEPS, "  //" + INIT_STEPS)]),
    ("an init that saves first", "calls save() itself", [(INIT_STEPS, "  save();\n" + INIT_STEPS)]),
    ("an init that drops after the steps", "calls drop_staged() itself",
     [(INIT_STEPS, INIT_STEPS + "  (void)drop_staged(NULL);\n")]),
    ("an init that ticks", "calls tick() itself", [(INIT_STEPS, INIT_STEPS + "  tick(NULL);\n")]),
    ("an init that writes NV", "calls nvm3_writeData() itself",
     [(INIT_STEPS, INIT_STEPS + "  nvm3_writeData(nvm3_defaultHandle, NV_KEY_FW_TRIAL, &rec, sizeof rec);\n")]),
    ("a tick that drops by itself", "the tick answers", [(TICK_STEPS, "      (void)drop_staged(NULL);\n")]),
    ("a tick that saves after the steps", "the tick answers", [(TICK_STEPS, TICK_STEPS + "      save();\n")]),
    ("a second place that drops the record", "is called outside drop_staged()",
     [(TICK_STEPS, "      fw_slot_forget_staged();\n" + TICK_STEPS)]),
    ("a drop that ignores the slot's result", "does not return false when",
     [(DROP_IF, "  (void)fw_slot_drop_staged(s_trial.drop_version);\n  if (false) {\n")]),
    ("a drop of another version", "does not return false when",
     [(DROP_IF, "  if (!fw_slot_drop_staged(s_trial.rec.new_version)) {\n")]),
    ("a drop that forgets whatever is staged", "does not return false when",
     [(DROP_IF, "  fw_slot_forget_staged();\n" + DROP_IF)]),
    ("a drop that fails on success", "does not end in return true",
     [(DROP_FAILS, DROP_FAILS.replace("return true", "return false"))]),
    ("a drop that saves", "drop_staged() calls save()", [(DROP_IF, "  save();\n" + DROP_IF)]),
]


def self_test(text):
    """The faults the check misses, or that no longer plant, as lines; none when it holds."""
    missed = ["the port as it is: %s" % p for p in problems(text)]
    for name, words, edits in FAULTS:
        planted = text
        for old, new in edits:
            if planted.count(old) != 1:
                missed.append("%s: its text is in the port %d times, not once" % (name, planted.count(old)))
                break
            planted = planted.replace(old, new)
        else:
            found = problems(planted)
            if not any(words in p for p in found):
                missed.append("%s: not found (%s)" % (name, "; ".join(found) or "no problem"))
    return missed


def main():
    args = sys.argv[1:]
    testing = args[:1] == ["--self-test"]
    path = args[-1]
    with open(path) as f:
        text = f.read()
    found = self_test(text) if testing else problems(text)
    for p in found:
        print("%s: %s" % ("trial_port_order.py --self-test" if testing else path, p))
    if testing and not found:
        print("trial_port_order.py: %d planted faults found" % len(FAULTS))
    return 1 if found else 0


if __name__ == "__main__":
    sys.exit(main())
