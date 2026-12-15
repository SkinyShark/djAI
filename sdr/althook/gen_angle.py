"""Generate signed atan2 bytes indexed by jointly normalized y and x."""
import math

BITS = 6
SIZE = 1 << BITS

def coordinate(index):
    if index == 0:
        return 0
    return (index if index < SIZE // 2 else index - SIZE) + 0.5

print('#include "quad.h"')
print('const uint8_t quad_angle[1 << (2 * QUAD_LUT_BITS)] = {')
for y in range(SIZE):
    values = [
        round(math.atan2(coordinate(y), coordinate(x)) * 127 / math.pi) & 255
        for x in range(SIZE)
    ]
    for start in range(0, SIZE, 16):
        print('    ' + ', '.join(map(str, values[start:start + 16])) + ',')
print('};')
