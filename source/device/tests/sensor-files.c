/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "NezhaSensorFiles.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
static int file(void *v,const char *path,const uint8_t **data,uint32_t *n) {
    (void)v;if (strcmp(path,"/sensor/registry/tcs") && strcmp(path,"/vendor/dsp/adsp/tcs-config")) return 39;*data=(const uint8_t *)"OEM-data";*n=8;return 0;
}
static int prop(void *v,const char *key,const char **value) {(void)v;if (strcmp(key,"sensor.property")) return 39;*value="actual";return 0;}
static int directory(void *v,const char *path,uint32_t at,const char **name,int *end) {
    (void)v;if (strcmp(path,"/sensor/registry")) return 39;*name=at ? 0:"tcs";*end=at!=0;return 0;
}
static unsigned module(NezhaSensorFiles *s,const char *name) {
    uint32_t in[2]={(uint32_t)strlen(name)+1,0},out[2]={0};
    QcomRpcArg a[]={{in,8},{(void *)name,in[0]},{out,8},{0,0}};
    assert(!nezha_sensor_files_invoke(s,0,0x20200,a,4) && !out[1]);return out[0];
}
int main(void) {
    NezhaSensorFiles s={0};NezhaSensorFileOps ops={0,file,prop,directory,0};assert(!nezha_sensor_files_prepare(&s,&ops));
    unsigned handle=module(&s,"apps_std"),property=module(&s,"sns_registry");assert(handle!=property);
    char path[]="/sensor/registry/tcs",mode[]="rb";uint32_t in[3]={sizeof path,sizeof mode},out[2]={0};uint8_t data[96]={0};
    QcomRpcArg open[]={{in,8},{path,sizeof path},{mode,sizeof mode},{out,4}};
    assert(!nezha_sensor_files_invoke(&s,handle,0x00030100,open,4));in[0]=out[0];in[1]=5;
    QcomRpcArg read[]={{in,8},{out,8},{data,5}};assert(!nezha_sensor_files_invoke(&s,handle,0x04010200,read,3));
    assert(out[0]==5 && !out[1] && !memcmp(data,"OEM-d",5));
    assert(!nezha_sensor_files_invoke(&s,handle,0x04010200,read,3) && out[0]==3 && out[1]);
    assert(nezha_sensor_files_invoke(&s,handle,0x05020000,read,3)==0x31);
    QcomRpcArg length[]={{in,4},{out,8}};assert(!nezha_sensor_files_invoke(&s,handle,0x0a010100,length,2) && out[0]==8);
    in[1]=0;in[2]=0;QcomRpcArg seek[]={{in,12}};assert(!nezha_sensor_files_invoke(&s,handle,0x09010000,seek,1));
    char key[]="sensor.property";in[0]=sizeof key;in[1]=96;
    QcomRpcArg prop_args[]={{in,8},{key,sizeof key},{data,96}};
    assert(!nezha_sensor_files_invoke(&s,property,0x00020100,prop_args,3) && !strcmp((char *)data,"actual"));
    prop_args[2].bytes=8;assert(nezha_sensor_files_invoke(&s,property,0x00020100,prop_args,3)==0xe);
    in[0]=31;in[1]=sizeof path;QcomRpcArg stat[]={{in,8},{path,sizeof path},{data,96}};
    assert(!nezha_sensor_files_invoke(&s,handle,0x1f020100,stat,3) && data[40]==8 && data[24]==0x24 && data[25]==0x81);
    char dir[]="/sensor/registry";in[0]=sizeof dir;
    QcomRpcArg opendir[]={{in,4},{dir,sizeof dir},{data,8}};assert(!nezha_sensor_files_invoke(&s,handle,0x1a020100,opendir,3));
    uint64_t id;memcpy(&id,data,8);uint8_t entry[264];QcomRpcArg readdir[]={{&id,8},{entry,264}};
    assert(!nezha_sensor_files_invoke(&s,handle,0x1c010100,readdir,2) && !strcmp((char *)entry+4,"tcs") && !entry[260]);
    assert(!nezha_sensor_files_invoke(&s,handle,0x1c010100,readdir,2) && entry[260]);
    // Real010 scalar0x13050100:16-byte primitive, four strings, one FILE.
    char environment[]="ADSP_LIBRARY_PATH",separator[]=";",readmode[]="r";
    uint32_t env_in[4]={sizeof environment,sizeof separator,sizeof path,sizeof readmode},env_out=0;
    QcomRpcArg env_open[]={{env_in,16},{environment,sizeof environment},{separator,sizeof separator},
                           {path,sizeof path},{readmode,sizeof readmode},{&env_out,4}};
    assert(!nezha_sensor_files_invoke(&s,handle,0x13050100,env_open,6));
    assert(env_out && s.files[env_out-1].bytes==8);
    in[0]=env_out;in[1]=8;read[2].bytes=8;
    assert(!nezha_sensor_files_invoke(&s,handle,0x04010200,read,3) && out[0]==8 && !memcmp(data,"OEM-data",8));
    // A relative name follows Qualcomm's subsystem directory, then base path.
    char relative[]="tcs-config";env_in[2]=sizeof relative;env_open[3]=(QcomRpcArg){relative,sizeof relative};
    assert(!nezha_sensor_files_invoke(&s,handle,0x13050100,env_open,6));
    char missing[]="absent-config";env_in[2]=sizeof missing;env_open[3]=(QcomRpcArg){missing,sizeof missing};
    assert(nezha_sensor_files_invoke(&s,handle,0x13050100,env_open,6)==39);
    env_open[5].bytes=3;assert(nezha_sensor_files_invoke(&s,handle,0x13050100,env_open,6)==0xe);env_open[5].bytes=4;
    char write_mode[]="w";env_open[4]=(QcomRpcArg){write_mode,sizeof write_mode};
    assert(nezha_sensor_files_invoke(&s,handle,0x13050100,env_open,6)==0x31);
    assert(nezha_sensor_files_invoke(&s,0x9876,0,0,0)==0x2c);
    puts("Sensor files: actual module handles, OEM bytes, read/EOF/seek, readonly writes, property ABI, stat and directory passed");
}
