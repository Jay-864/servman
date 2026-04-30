/*
 * deps.c – Dependency resolution via topological sort (Kahn's algorithm).
 *
 * Produces a valid start order for all enabled services respecting
 * their After= declarations. Returns -1 if a dependency cycle exists.
 */

#include <stdio.h>
#include <string.h>

#include "servman.h"

int deps_resolve_start_order(Service **out, int *out_count)
{
    Service *all[MAX_SERVICES];
    int      n = 0;

    for (Service *s = registry_first(); s; s = s->next)
        if (s->enabled) all[n++] = s;

    /* Compute in-degree: how many of its declared deps are in our set */
    int indegree[MAX_SERVICES] = {0};
    for (int i = 0; i < n; i++) {
        for (int d = 0; d < all[i]->dep_count; d++) {
            for (int j = 0; j < n; j++) {
                if (strcmp(all[j]->name, all[i]->depends_on[d]) == 0) {
                    indegree[i]++;
                    break;
                }
            }
        }
    }

    /* Seed the queue with zero-in-degree nodes */
    int queue[MAX_SERVICES];
    int qhead = 0, qtail = 0;
    for (int i = 0; i < n; i++)
        if (indegree[i] == 0) queue[qtail++] = i;

    int processed = 0;
    while (qhead < qtail) {
        int idx = queue[qhead++];
        out[processed++] = all[idx];

        /* Decrement in-degree of every service that depends on this one */
        for (int i = 0; i < n; i++) {
            if (i == idx) continue;
            for (int d = 0; d < all[i]->dep_count; d++) {
                if (strcmp(all[i]->depends_on[d], all[idx]->name) == 0) {
                    if (--indegree[i] == 0)
                        queue[qtail++] = i;
                    break;
                }
            }
        }
    }

    if (processed != n) {
        log_error("deps: cycle detected in dependency graph");
        return -1;
    }

    *out_count = processed;
    return 0;
}
