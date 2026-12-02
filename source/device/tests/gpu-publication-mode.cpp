#include "NezhaGpuPublicationMode.h"
#include <cassert>
#include <climits>
#include <cstdio>
#include <initializer_list>

int main()
{
    assert(nezhaGpuPublicationMode(0) == NezhaGpuPublicationMode::Off);
    assert(nezhaGpuPublicationMode(1) == NezhaGpuPublicationMode::Rendering);
    assert(nezhaGpuPublicationMode(2) == NezhaGpuPublicationMode::Diagnostic);
    for (int input : {-1, 3, 99, INT_MIN, INT_MAX})
        assert(nezhaGpuPublicationMode(input) == NezhaGpuPublicationMode::Invalid);
    for (int input = -32; input <= 32; ++input)
        assert(nezhaGpuUsesDisplayFences(nezhaGpuPublicationMode(input)) == (input == 1));
    std::puts("PASS real publication-mode helper: only rendering selects GPU display fences;diagnostic/off/invalid do not");
}
