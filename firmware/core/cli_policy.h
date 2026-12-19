// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

/* cli_policy — which console lines a secure build answers over the mesh.
 *
 * The gateway runs console commands on a node through the node protocol's
 * `cmd` request. A secure build (NODESCALE_SECURE_BUILD) answers a line only
 * when it matches one of the mesh-read patterns in mesh_commands.h, which
 * shared/mesh_commands.py generates: the same words, as many of them, with
 * "*" matching any one word. Everything else is refused, so a command that
 * runs code, erases or reconfigures the node, and any command no one has
 * classed yet, answers over USB only. USB never comes through here. Its
 * callers are the mesh's `cmd` (node_proto.c) and an application's
 * nodescale.cli.run() (node/cli.c's cli_vm_post()), held to the same lines.
 *
 * Words are split on spaces and tabs, as the console splits them, and
 * compared exactly: a line the console would read differently (another
 * case, say) matches nothing and is refused, which fails closed.
 *
 * A pure header: every function is a total function of its arguments, so
 * tests/test_node_proto.c and tests/test_cli_vm.c compile it on the host.
 */

#ifndef CLI_POLICY_H
#define CLI_POLICY_H

#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#include "mesh_commands.h"

#define CLI_POLICY_REFUSAL MESH_COMMANDS_REFUSAL

static inline bool cli_policy_is_space(char c) { return c == ' ' || c == '\t'; }

/* The next word of @p s from @p *at: its start and length (0 at the end). */
static inline size_t cli_policy_word(const char *s, size_t *at, const char **start)
{
  while (cli_policy_is_space(s[*at])) {
    (*at)++;
  }
  *start = s + *at;
  size_t n = 0;
  while (s[*at] != '\0' && !cli_policy_is_space(s[*at])) {
    (*at)++;
    n++;
  }
  return n;
}

/* Whether @p line matches @p pattern word for word. */
static inline bool cli_policy_matches(const char *line, const char *pattern)
{
  size_t li = 0;
  size_t pi = 0;
  for (;;) {
    const char *lw;
    const char *pw;
    size_t ln = cli_policy_word(line, &li, &lw);
    size_t pn = cli_policy_word(pattern, &pi, &pw);
    if (ln == 0 || pn == 0) {
      return ln == 0 && pn == 0;   /* the same number of words */
    }
    bool any = pn == 1 && pw[0] == '*';
    if (!any && (ln != pn || memcmp(lw, pw, ln) != 0)) {
      return false;
    }
  }
}

/* Whether a secure build answers @p line over the mesh. */
static inline bool cli_policy_mesh_allowed(const char *line)
{
  for (size_t i = 0; MESH_READ_PATTERNS[i] != NULL; i++) {
    if (cli_policy_matches(line, MESH_READ_PATTERNS[i])) {
      return true;
    }
  }
  return false;
}

#endif /* CLI_POLICY_H */
