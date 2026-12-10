/* Indexed, parent-before-child tree for the bounded AIR CFG.
 * Inspired by https://github.com/tlack/atree's separate index and data columns.
 * Instead of walking pointers or parents, cache each root path in one word.
 * Node indices in this table are topological tree indices, not block IDs. */
#pragma once
#include <stdint.h>

enum { AIR_INDEX_TREE_CAPACITY = 64 };

typedef struct {
  uint64_t path[AIR_INDEX_TREE_CAPACITY];
} AirIndexTree64;

static inline uint64_t air_index_tree_bit(unsigned node) {
  return UINT64_C(1) << node;
}

static inline void air_index_tree_root(AirIndexTree64 *tree, unsigned root) {
  tree->path[root] = air_index_tree_bit(root);
}

static inline void air_index_tree_append(AirIndexTree64 *tree, unsigned node,
                                         unsigned parent) {
  tree->path[node] = tree->path[parent] | air_index_tree_bit(node);
}

/* Both nodes must be in the same rooted tree. Since indices increase along
 * a path, the highest common bit is their deepest common ancestor. */
static inline unsigned air_index_tree_lca(uint64_t common) {
  return 63u - (unsigned)__builtin_clzll(common);
}
