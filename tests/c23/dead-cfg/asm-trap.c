extern void missing_in_dead_trap(void);
static volatile int effects;

void live_trap(int condition) {
  if (condition)
    __asm__("int3");
}

static int via_goto(int enter) {
  if (enter) goto reached;
  if (0) {
    __asm__("int3");
reached:
    return 17;
  }
  return 3;
}

static int via_case(int value) {
  switch (value) {
    case 0:
    if (0) {
      __asm__("ud2");
      case 2: return 5;
    }
    default: return 9;
  }
}

static int via_computed_goto(void) {
  void *volatile target = &&reached;
  goto *target;
  if (0) {
    __asm__("int3");
reached:
    return 19;
  }
  return 7;
}

int main(void) {
  if ((++effects, 0)) {
    missing_in_dead_trap();
    __asm__("\tint3\n");
  }
  if (1) {
    ++effects;
  } else {
    missing_in_dead_trap();
    __asm__ volatile("ud2" ::: "memory");
  }
  live_trap(0);
  return effects != 2 || via_goto(1) != 17 || via_goto(0) != 3 ||
    via_case(2) != 5 || via_case(1) != 9 || via_computed_goto() != 19;
}
