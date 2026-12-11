#!/usr/bin/env python3
# Exercise production finalization, native placeholder semantics and request intake.
import argparse
import shutil
import subprocess
import sys
from pathlib import Path

parser=argparse.ArgumentParser()
parser.add_argument('--work',type=Path,required=True)
parser.add_argument('--protocol-only',action='store_true')
args=parser.parse_args()
root=Path(__file__).resolve().parents[1]
args.work.mkdir(parents=True,exist_ok=True)
apps=(args.work/'private/var/containers/Bundle/Application').resolve()
apps.mkdir(parents=True,exist_ok=True)
service=(root/'userland/nezha-stored.mm').read_text()
def production_helper(name):
    position=service.index('\n'+name+'(')
    start=service.rfind('\nstatic ',0,position)+1
    end=service.index('\n}\n',position)+3
    return service[start:end]
watch_logic='#define RW_FPDEC_REQ_PREFIX ".rw_fpdec_req_"\n'+''.join(
    production_helper(name) for name in ('rw_fpdec_ends_with_ci',
        'rw_fpdec_is_req_filename','rw_fpdec_normalize_bundle_path'))
protocol_headers=r'''
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <stdbool.h>
#include <stdlib.h>
'''
protocol_fixture=r'''
int main(void)
{
    struct { const char *name; bool valid; } names[]={
        {".rw_fpdec_req_12_0",true},
        {".rw_fpdec_req_1_4294967295",true},
        {".rw_fpdec_req_",false},
        {".rw_fpdec_req_12_",false},
        {".rw_fpdec_req_12_0.tmp",false},
        {".rw_fpdec_pending_12_0",false},
        {".rw_fpdec_req_12_0_1",false},
        {".rw_fpdec_done_12_0",false},
    };
    for(size_t i=0;i<sizeof(names)/sizeof(names[0]);i++) {
        if(rw_fpdec_is_req_filename(names[i].name)!=names[i].valid)return 10+(int)i;
    }
    char path[1024];
    const char *app_root="/private/var/containers/Bundle/Application";
    if(!rw_fpdec_normalize_bundle_path(app_root,
        "/var/containers/Bundle/Application/temp/Customer.app",path,sizeof(path)))return 30;
    if(strcmp(path,"/private/var/containers/Bundle/Application/temp/Customer.app"))return 31;
    if(rw_fpdec_normalize_bundle_path(app_root,
        "/private/var/containers/Bundle/Application/../Outside.app",path,sizeof(path)))return 32;
    if(rw_fpdec_normalize_bundle_path(app_root,
        "/private/var/containers/Bundle/ApplicationOther/Customer.app",path,sizeof(path)))return 33;
    if(rw_fpdec_normalize_bundle_path(app_root,
        "/private/var/installd/staging/Customer.app",path,sizeof(path)))return 34;
    printf("{\"installer_protocol_tests\":12,\"status\":\"passed\"}\n");
    return 0;
}
'''
protocol_source=args.work/'installer-protocol-test.cpp'
protocol_source.write_text(protocol_headers+watch_logic+protocol_fixture)
native_flags=[]
if sys.platform=='darwin':
    cxx=subprocess.check_output(['xcrun','--sdk','macosx','--find','clang++'],text=True).strip()
    protocol_sdk=subprocess.check_output(['xcrun','--sdk','macosx','--show-sdk-path'],text=True).strip()
    native_flags=['-isysroot',protocol_sdk]
else:
    cxx=shutil.which('clang++') or shutil.which('g++')
if cxx is None:
    raise RuntimeError('native C++ compiler missing')
protocol_binary=args.work/'installer-protocol-test'
subprocess.run([cxx,*native_flags,'-std=c++17','-O2','-Wall','-Wextra','-Werror',
    str(protocol_source),'-o',str(protocol_binary)],check=True)
subprocess.run([str(protocol_binary)],check=True,timeout=10)
if args.protocol_only:
    raise SystemExit(0)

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
#include <stdbool.h>
#include <string.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <errno.h>
static void rw_log(const char *fmt,...) { (void)fmt; }
'''
fixture=r'''
static NSString *fixtureRoot;
static NSString *fixtureBundlePath;
static NSString *fixtureStagingPath;
static NSString *expectedRequestPath;
static volatile int stopWorker;
static volatile int requestCount;
static volatile int invalidRequests;
static int fixtureMode;
static int originalCalls;
@interface FixtureBundle : NSObject
@property(nonatomic,strong) NSURL *bundleURL;
@property(nonatomic,getter=isPlaceholder) BOOL placeholder;
@end
@implementation FixtureBundle
@end
@interface FixtureContainer : NSObject
@property(nonatomic,strong) NSURL *bundleURL;
@end
@implementation FixtureContainer
@end
@interface FixtureInstallable : NSObject
@property(nonatomic,strong) FixtureBundle *bundle;
@property(nonatomic,strong) FixtureContainer *bundleContainer;
@property(nonatomic,getter=isPlaceholderInstall) BOOL placeholderInstall;
@end
@implementation FixtureInstallable
@end

static void fixture_write_customer(NSString *path)
{
    [[NSFileManager defaultManager] createDirectoryAtPath:path
        withIntermediateDirectories:YES attributes:nil error:nil];
    [@{@"CFBundleIdentifier":@"fixture.customer",@"CFBundleExecutable":@"Customer"}
        writeToFile:[path stringByAppendingPathComponent:@"Info.plist"] atomically:YES];
    uint32_t executable[8]={0xfeedfacf,0x0100000c,2,2,0,0,0,0};
    [[NSData dataWithBytes:executable length:sizeof(executable)]
        writeToFile:[path stringByAppendingPathComponent:@"Customer"] atomically:YES];
    [@"native-finalize-created" writeToFile:[path stringByAppendingPathComponent:@"native-created"]
        atomically:YES encoding:NSUTF8StringEncoding error:nil];
}
static BOOL fixture_finalize(id self, SEL cmd, NSError *__autoreleasing *error)
{
    (void)self; (void)cmd;
    originalCalls++;
    if (fixtureMode==3) {
        if(error)*error=[NSError errorWithDomain:@"NativeOriginal" code:7 userInfo:nil];
        return NO;
    }
    if(fixtureMode==6 || fixtureMode==7 || fixtureMode==8 || fixtureMode==9) {
        [[NSFileManager defaultManager] createDirectoryAtPath:fixtureBundlePath
            withIntermediateDirectories:YES attributes:nil error:nil];
        if(fixtureMode==6 || fixtureMode==7) {
            [@{@"CFBundleIdentifier":@"fixture.placeholder"} writeToFile:
                [fixtureBundlePath stringByAppendingPathComponent:@"Info.plist"] atomically:YES];
        }
    } else {
        fixture_write_customer(fixtureBundlePath);
    }
    return YES;
}
static void *fixture_worker(void *unused)
{
    (void)unused;
    while(!__atomic_load_n(&stopWorker,__ATOMIC_ACQUIRE)) {
        @autoreleasepool {
            NSArray *files=[[NSFileManager defaultManager] contentsOfDirectoryAtPath:fixtureRoot error:nil];
            for(NSString *name in files) {
                if(!rw_fpdec_is_req_filename(name.UTF8String))continue;
                NSString *req=[fixtureRoot stringByAppendingPathComponent:name];
                NSString *path=[NSString stringWithContentsOfFile:req encoding:NSUTF8StringEncoding error:nil];
                char normalized[1024];
                BOOL valid_path=path!=nil && rw_fpdec_normalize_bundle_path(
                    fixtureRoot.fileSystemRepresentation,path.fileSystemRepresentation,
                    normalized,sizeof(normalized));
                BOOL valid=valid_path && [path isEqual:expectedRequestPath] &&
                    nezha_installd_bundle_has_program(path) &&
                    [[NSFileManager defaultManager] fileExistsAtPath:
                        [path stringByAppendingPathComponent:@"native-created"]];
                __atomic_fetch_add(&requestCount,1,__ATOMIC_RELAXED);
                if(!valid)__atomic_fetch_add(&invalidRequests,1,__ATOMIC_RELAXED);
                BOOL pass=valid && fixtureMode!=2;
                unsigned inspected=fixtureMode==5?0u:(valid?1u:0u);
                NSDictionary *reply=@{@"status":pass?@"ready":@"error",
                    @"rc":@(fixtureMode==2?1:0),@"inspected":@(inspected),
                    @"unmatched":@0,@"errors":@(fixtureMode==2?1:0)};
                NSData *bytes=[NSJSONSerialization dataWithJSONObject:reply options:0 error:nil];
                NSString *suffix=[name substringFromIndex:[@".rw_fpdec_req_" length]];
                NSString *done=[fixtureRoot stringByAppendingPathComponent:
                    [@".rw_fpdec_done_" stringByAppendingString:suffix]];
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
    fixtureMode=mode;originalCalls=0;requestCount=0;invalidRequests=0;stopWorker=0;
    NSString *armed=[fixtureRoot stringByAppendingPathComponent:@".rw_fpdec_armed"];
    [[NSFileManager defaultManager] removeItemAtPath:fixtureBundlePath error:nil];
    [[NSFileManager defaultManager] removeItemAtPath:fixtureStagingPath error:nil];
    if(mode==4)[[NSFileManager defaultManager] removeItemAtPath:armed error:nil];
    else [@"1" writeToFile:armed atomically:YES encoding:NSUTF8StringEncoding error:nil];
    FixtureBundle *bundle=[FixtureBundle new];
    bundle.bundleURL=[NSURL fileURLWithPath:fixtureBundlePath];
    bundle.placeholder=mode==7;
    FixtureContainer *container=[FixtureContainer new];
    container.bundleURL=[NSURL fileURLWithPath:fixtureBundlePath];
    FixtureInstallable *object=[FixtureInstallable new];
    object.bundle=bundle;
    object.bundleContainer=container;
    object.placeholderInstall=mode==6;
    expectedRequestPath=fixtureBundlePath;
    if(mode==8) {
        fixture_write_customer(fixtureStagingPath);
        bundle.bundleURL=[NSURL fileURLWithPath:fixtureStagingPath];
        expectedRequestPath=fixtureStagingPath;
    }
    if(mode==10) {
        [[NSFileManager defaultManager] createDirectoryAtPath:fixtureStagingPath
            withIntermediateDirectories:YES attributes:nil error:nil];
        bundle.bundleURL=[NSURL fileURLWithPath:fixtureStagingPath];
    }
    pthread_t worker;
    if(pthread_create(&worker,NULL,fixture_worker,NULL))return 90;
    __autoreleasing NSError *error=nil;
    BOOL result=hook_mi_finalize_installation(object,
        sel_registerName("finalizeInstallationWithError:"),&error);
    __atomic_store_n(&stopWorker,1,__ATOMIC_RELEASE);
    pthread_join(worker,NULL);
    if(originalCalls!=1 || invalidRequests!=0)return 10+mode;
    if((mode==1 || mode==8 || mode==10) && (!result || error || requestCount!=1))return 20+mode;
    if((mode==2 || mode==5) && (result || !error || requestCount!=1))return 20+mode;
    if(mode==3 && (result || ![error.domain isEqual:@"NativeOriginal"] ||
        error.code!=7 || requestCount!=0))return 20+mode;
    if((mode==4 || mode==6 || mode==7) && (!result || error || requestCount!=0))return 20+mode;
    if(mode==9 && (result || !error || requestCount!=0))return 20+mode;
    if(mode==6 || mode==7 || mode==8 || mode==9) {
        if([[NSFileManager defaultManager] fileExistsAtPath:
            [fixtureBundlePath stringByAppendingPathComponent:@"Customer"]])return 40+mode;
    }
    for(NSString *name in [[NSFileManager defaultManager] contentsOfDirectoryAtPath:fixtureRoot error:nil]) {
        if([name hasPrefix:@".rw_fpdec_pending_"] || rw_fpdec_is_req_filename(name.UTF8String))return 60+mode;
    }
    printf("CASE %d PASS native_calls=%d requests=%d result=%d\n",
        mode,originalCalls,requestCount,result?1:0);
    return 0;
}
int main(int argc,char **argv)
{
    if(argc!=2)return 2;
    @autoreleasepool {
        fixtureRoot=[NSString stringWithUTF8String:argv[1]];
        fixtureBundlePath=[fixtureRoot stringByAppendingPathComponent:@"FutureContainer/Fixture.app"];
        fixtureStagingPath=[fixtureRoot stringByAppendingPathComponent:@"NativeTemporaryContainer/Fixture.app"];
        orig_mi_finalize_installation=fixture_finalize;
        for(int i=1;i<=10;i++){int code=one_case(i);if(code)return code;}
        printf("{\"installer_prepare_tests\":10,\"status\":\"passed\"}\n");
    }
    return 0;
}
'''
target=args.work/'installer-prepare-test.m'
target.write_text(headers+watch_logic+production+fixture)
clang=subprocess.check_output(['xcrun','--sdk','macosx','--find','clang'],text=True).strip()
sdk=subprocess.check_output(['xcrun','--sdk','macosx','--show-sdk-path'],text=True).strip()
binary=args.work/'installer-prepare-test'
subprocess.run([clang,'-isysroot',sdk,'-O2','-fobjc-arc','-framework','Foundation',
    str(target),'-o',str(binary)],check=True)
subprocess.run([str(binary),str(apps)],check=True,timeout=60)
