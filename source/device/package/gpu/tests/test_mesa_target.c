/* SPDX-License-Identifier: MIT */
/* The real Mesa matcher/table, not a replacement lookup implementation. */
#include <stdio.h>
#include <string.h>
#include "freedreno/common/freedreno_dev_info.h"

int main(void)
{
    /* Darwin KMD's deprecated numeric ID is retained; chip_id selects A840. */
    const struct fd_dev_id ids[] = {
        {0x44u * 100 + 0x05u * 10 + 0x0au, 0x44050a31ull},
        {0, 0xffff44050a31ull}, {0, 0x123444050a31ull}
    };
    const struct fd_dev_info *first = NULL;
    for (unsigned i = 0; i < sizeof(ids) / sizeof(ids[0]); ++i) {
        const struct fd_dev_info *info = fd_dev_info_raw(&ids[i]);
        assert(info && info->chip == 8 && info->num_slices == 3 && info->num_ccu == 6);
        assert(strcmp(fd_dev_name(&ids[i]), "Adreno (TM) 840") == 0);
        assert(fd_dev_gen(&ids[i]) == 8);
        if (first) assert(first == info);
        first = info;
    }
    const struct fd_dev_id incompatible = {0, 0x44050a21ull};
    assert(fd_dev_info_raw(&incompatible) == NULL);
    puts("PASS: actual Mesa matcher selects A840/gen8, 3 slices/6 CCUs; fuse wildcard and incompatible revision checked");
}
