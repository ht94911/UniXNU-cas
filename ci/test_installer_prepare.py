#!/usr/bin/env python3
"""Exercise the production native finalizer and its file receipt protocol."""
import argparse
import subprocess
from pathlib import Path

parser=argparse.ArgumentParser()
parser.add_argument('--work',type=Path,required=True)
args=parser.parse_args()
root=Path(__file__).resolve().parents[1]
args.work.mkdir(parents=True,exist_ok=True)
apps=(args.work/'private/var/containers/Bundle/Application').resolve()
apps.mkdir(parents=True,exist_ok=True)
source=(root/'userland/libNezhaStore27.m').read_text()
start=source.index('static BOOL (*orig_mi_finalize_installation)')
end=source.index('\nstatic bool\ninstall_nezha_installd_sinf_hook',start)
production=source[start:end].replace('/private/var/containers/Bundle/Application',str(apps))
headers=r'''
#import <Foundation/Foundation.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>
#include <stdint.h>
#include <string.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
static void rw_log(const char *fmt,...) { (void)fmt; }
'''
fixture=r'''
static NSString *fixtureRoot;
static NSString *fixtureBundlePath;
static volatile int stopWorker;
static volatile int requestCount;
static int fixtureMode;
static int originalCalls;
@interface FixtureContainer : NSObject
@property(nonatomic,strong) NSURL *bundleURL;
@end
@implementation FixtureContainer
@end
@interface FixtureInstallable : NSObject
@property(nonatomic,strong) FixtureContainer *bundleContainer;
@end
@implementation FixtureInstallable
@end

static BOOL fixture_finalize(id self, SEL cmd, NSError *__autoreleasing *error)
{
    (void)self; (void)cmd;
    originalCalls++;
    if (fixtureMode==3) {
        if(error)*error=[NSError errorWithDomain:@"NativeOriginal" code:7 userInfo:nil];
        return NO;
    }
    [[NSFileManager defaultManager] createDirectoryAtPath:fixtureBundlePath
        withIntermediateDirectories:YES attributes:nil error:nil];
    [@"native-finalize-created" writeToFile:[fixtureBundlePath stringByAppendingPathComponent:@"native-created"]
        atomically:YES encoding:NSUTF8StringEncoding error:nil];
    return YES;
}
static void *fixture_worker(void *unused)
{
    (void)unused;
    while(!__atomic_load_n(&stopWorker,__ATOMIC_ACQUIRE)) {
        @autoreleasepool {
            NSArray *files=[[NSFileManager defaultManager] contentsOfDirectoryAtPath:fixtureRoot error:nil];
            for(NSString *name in files) {
                if(![name hasPrefix:@".rw_fpdec_req_"])continue;
                NSString *req=[fixtureRoot stringByAppendingPathComponent:name];
                NSString *path=[NSString stringWithContentsOfFile:req encoding:NSUTF8StringEncoding error:nil];
                if(!path || !path.length)continue;
                BOOL nativePresent=[[NSFileManager defaultManager] fileExistsAtPath:
                    [path stringByAppendingPathComponent:@"native-created"]];
                __atomic_fetch_add(&requestCount,1,__ATOMIC_RELAXED);
                BOOL pass=nativePresent && fixtureMode!=2;
                unsigned inspected=fixtureMode==5?0u:(nativePresent?1u:0u);
                NSDictionary *reply=@{@"status":pass?@"ready":@"error",
                    @"rc":@(fixtureMode==2?1:0),@"inspected":@(inspected),@"unmatched":@0,@"errors":@(fixtureMode==2?1:0)};
                NSData *bytes=[NSJSONSerialization dataWithJSONObject:reply options:0 error:nil];
                NSString *suffix=[name substringFromIndex:[@".rw_fpdec_req_" length]];
                NSString *done=[fixtureRoot stringByAppendingPathComponent:[@".rw_fpdec_done_" stringByAppendingString:suffix]];
                usleep(20000);
                [bytes writeToFile:done atomically:YES];
                [[NSFileManager defaultManager] removeItemAtPath:req error:nil];
                break;
            }
        }
        usleep(10000);
    }
    return NULL;
}
static int one_case(int mode)
{
    fixtureMode=mode;originalCalls=0;requestCount=0;stopWorker=0;
    NSString *armed=[fixtureRoot stringByAppendingPathComponent:@".rw_fpdec_armed"];
    [[NSFileManager defaultManager] removeItemAtPath:fixtureBundlePath error:nil];
    if(mode==4)[[NSFileManager defaultManager] removeItemAtPath:armed error:nil];
    else [@"1" writeToFile:armed atomically:YES encoding:NSUTF8StringEncoding error:nil];
    FixtureContainer *container=[FixtureContainer new];
    container.bundleURL=[NSURL fileURLWithPath:fixtureBundlePath];
    FixtureInstallable *object=[FixtureInstallable new];
    object.bundleContainer=container;
    pthread_t worker;
    if(pthread_create(&worker,NULL,fixture_worker,NULL))return 90;
    __autoreleasing NSError *error=nil;
    BOOL result=hook_mi_finalize_installation(object,
        sel_registerName("finalizeInstallationWithError:"),&error);
    __atomic_store_n(&stopWorker,1,__ATOMIC_RELEASE);
    pthread_join(worker,NULL);
    if(originalCalls!=1)return 10+mode;
    if(mode==1 && (!result || error || requestCount!=1))return 20+mode;
    if(mode==2 && (result || !error || requestCount!=1))return 20+mode;
    if(mode==3 && (result || ![error.domain isEqual:@"NativeOriginal"] || error.code!=7 || requestCount!=0))return 20+mode;
    if(mode==4 && (!result || error || requestCount!=0))return 20+mode;
    if(mode==5 && (result || !error || requestCount!=1))return 20+mode;
    printf("CASE %d PASS native_calls=%d requests=%d result=%d\n",mode,originalCalls,requestCount,result?1:0);
    return 0;
}
int main(int argc,char **argv)
{
    if(argc!=2)return 2;
    @autoreleasepool {
        fixtureRoot=[NSString stringWithUTF8String:argv[1]];
        fixtureBundlePath=[fixtureRoot stringByAppendingPathComponent:@"Fixture.app"];
        orig_mi_finalize_installation=fixture_finalize;
        for(int i=1;i<=5;i++){int code=one_case(i);if(code)return code;}
        printf("{\"installer_prepare_tests\":5,\"status\":\"passed\"}\n");
    }
    return 0;
}
'''
target=args.work/'installer-prepare-test.m'
target.write_text(headers+production+fixture)
clang=subprocess.check_output(['xcrun','--sdk','macosx','--find','clang'],text=True).strip()
sdk=subprocess.check_output(['xcrun','--sdk','macosx','--show-sdk-path'],text=True).strip()
binary=args.work/'installer-prepare-test'
subprocess.run([clang,'-isysroot',sdk,'-O2','-fobjc-arc','-framework','Foundation',str(target),'-o',str(binary)],check=True)
subprocess.run([str(binary),str(apps)],check=True,timeout=60)

