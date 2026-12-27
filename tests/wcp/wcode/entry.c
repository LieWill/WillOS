extern unsigned helper(unsigned value);

unsigned entry(unsigned value) { return helper(value) + 1; }
