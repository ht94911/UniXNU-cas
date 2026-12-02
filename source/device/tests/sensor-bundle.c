/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Exercise the actual parser/provider on an externally produced private tar.
 * Prints only length/SHA-owned manifest inputs from the host, never contents. */
#include "NezhaSensorBundle.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
int main(int argc,char **argv) {
    assert(argc==2);FILE *f=fopen(argv[1],"rb");assert(f);
    assert(!fseek(f,0,SEEK_END));long n=ftell(f);assert(n>0 && n<=NEZHA_SENSOR_BUNDLE_CAPACITY);
    assert(!fseek(f,0,SEEK_SET));uint8_t *raw=calloc(1,NEZHA_SENSOR_BUNDLE_CAPACITY);assert(raw);
    assert(fread(raw,1,(size_t)n,f)==(size_t)n);assert(!fclose(f));
    NezhaSensorBundle *b=calloc(1,sizeof *b);assert(b);
    assert(!nezha_sensor_bundle_prepare(b,raw,NEZHA_SENSOR_BUNDLE_CAPACITY));
    unsigned files=0,properties=0;
    for (unsigned i=0;i<b->count;++i) {
        const NezhaSensorBundleEntry *e=&b->entry[i];if(e->directory)continue;
        const uint8_t *data=0;uint32_t bytes=0;char path[257]="/";
        memcpy(path+1,e->path,strlen(e->path)+1);
        assert(!nezha_sensor_bundle_file(b,path,&data,&bytes) && bytes==e->bytes && data==e->data);++files;
        if(!strncmp(e->path,"properties/",11)) {
            const char *value=0;assert(!nezha_sensor_bundle_property(b,e->path+11,&value) && value==(const char *)data);++properties;
        }
        char *slash=strrchr(path,'/');assert(slash);*slash=0;
        const char *name=0;int end=0,found=0;
        for (unsigned at=0;!end && at<=b->count;++at) {
            assert(!nezha_sensor_bundle_directory(b,path,at,&name,&end));
            if(!end && !strcmp(name,slash+1))found=1;
        }
        assert(found);
    }
    const uint8_t *data=0;uint32_t bytes=0;
    assert(nezha_sensor_bundle_file(b,"../unowned",&data,&bytes));
    assert(nezha_sensor_bundle_file(b,"/no/unowned",&data,&bytes));
    /* The actual checksum must reject a damaged produced tar. */
    raw[148]^=1;memset(b,0,sizeof *b);assert(nezha_sensor_bundle_prepare(b,raw,NEZHA_SENSOR_BUNDLE_CAPACITY));
    printf("Sensor bundle: %u exact readonly files, %u actual properties, directory enumeration and checksum passed\n",files,properties);
    free(b);free(raw);return 0;
}
