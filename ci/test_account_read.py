#!/usr/bin/env python3
"""Exercise native Objective-C account reader forwarding and its single retry."""
import argparse
import subprocess
from pathlib import Path

parser=argparse.ArgumentParser()
parser.add_argument('--work',type=Path,required=True)
args=parser.parse_args()
args.work.mkdir(parents=True,exist_ok=True)
root=Path(__file__).resolve().parents[1]
source=(root/'userland/libNezhaStore27.m').read_text()
start=source.index('static BOOL\nrw_acd_is_passcode_accessibility(')
end=source.index('static void (*orig_acd_kcm_set_item)',start)
sanitize=source[start:end]
start=source.index('/* BEGIN NEZHA_ACD_READ_COMPAT */')
end=source.index('/* END NEZHA_ACD_READ_COMPAT */',start)
readers=source[start:end]
headers=r'''
#import <Foundation/Foundation.h>
#import <CoreFoundation/CoreFoundation.h>
#import <objc/runtime.h>
#include <stdint.h>
#include <stdbool.h>
#include <unistd.h>
#include <stdio.h>
#define kSecAttrAccessControl CFSTR("fixture-access-control")
#define kSecAttrAccessible CFSTR("fixture-accessibility")
#define kSecUseAuthenticationContext CFSTR("fixture-authentication-context")
#define kSecAttrAccessibleWhenPasscodeSetThisDeviceOnly CFSTR("akpu")
#define kSecAttrAccessibleAfterFirstUnlockThisDeviceOnly CFSTR("cku")
static bool rw_hook_method(const char *class_name,const char *selector,bool class_method,
    IMP replacement,IMP *original)
{
    if(!class_method)return false;
    Class cls=objc_getClass(class_name);
    Method method=class_getClassMethod(cls,sel_registerName(selector));
    if(!method)return false;
    *original=method_getImplementation(method);
    method_setImplementation(method,replacement);
    return true;
}
'''
fixture=r'''
static int mode;
static int publicCalls;
static int privateCalls;
static BOOL expectedCheck;
static id expectedService;
static id expectedUsername;
static id expectedGroup;
static BOOL parametersValid;
@interface ACDKeychain : NSObject
+ (id)passwordForServiceName:(id)service username:(id)username accessGroup:(id)group
    options:(NSDictionary *)options error:(NSError *__autoreleasing *)error;
+ (id)_passwordForServiceName:(id)service username:(id)username accessGroup:(id)group
    checkInKeybag:(BOOL)check options:(NSDictionary *)options
    error:(NSError *__autoreleasing *)error;
@end
@implementation ACDKeychain
+ (id)passwordForServiceName:(id)service username:(id)username accessGroup:(id)group
    options:(NSDictionary *)options error:(NSError *__autoreleasing *)error
{
    publicCalls++;
    return [self _passwordForServiceName:service username:username accessGroup:group
        checkInKeybag:expectedCheck options:options error:error];
}
+ (id)_passwordForServiceName:(id)service username:(id)username accessGroup:(id)group
    checkInKeybag:(BOOL)check options:(NSDictionary *)options
    error:(NSError *__autoreleasing *)error
{
    privateCalls++;
    parametersValid=parametersValid && service==expectedService &&
        username==expectedUsername && group==expectedGroup && check==expectedCheck &&
        [options[@"unrelated-filter"] isEqual:@7] &&
        [options[@"sync-filter"] isEqual:@YES];
    BOOL forced=[options[(__bridge id)kSecAttrAccessible]
        isEqual:(__bridge id)kSecAttrAccessibleAfterFirstUnlockThisDeviceOnly];
    NSInteger code=0;
    if(mode==2 && !forced)code=-25293;
    if(mode==3)code=-25330;
    if(mode==4)code=-25300;
    if(mode==5)code=-42;
    if(mode==6 && !forced)code=-25308;
    if(mode==7 && options[(__bridge id)kSecAttrAccessControl])code=-25330;
    if(code) {
        if(error)*error=[NSError errorWithDomain:@"NativeReader" code:code userInfo:nil];
        return nil;
    }
    if(error)*error=nil;
    return @"opaque-fixture-value";
}
@end
static int one_case(int selected)
{
    mode=selected;publicCalls=0;privateCalls=0;parametersValid=YES;
    expectedCheck=selected!=6;expectedService=@"fixture-service";
    expectedUsername=@"fixture-user";expectedGroup=@"fixture-group";
    NSMutableDictionary *options=[@{@"unrelated-filter":@7,@"sync-filter":@YES} mutableCopy];
    if(selected==7)options[(__bridge id)kSecAttrAccessControl]=@YES;
    __autoreleasing NSError *error=nil;
    id result=[ACDKeychain passwordForServiceName:expectedService username:expectedUsername
        accessGroup:expectedGroup options:options error:selected==6?NULL:&error];
    if(publicCalls!=1 || !parametersValid)return 10+selected;
    int expectedReads=(selected==2 || selected==3 || selected==6)?2:1;
    if(privateCalls!=expectedReads)return 20+selected;
    if(selected==3 || selected==4 || selected==5) {
        NSInteger expected=selected==3?-25330:(selected==4?-25300:-42);
        if(result!=nil || error.code!=expected || ![error.domain isEqual:@"NativeReader"])return 30+selected;
    } else if(![result isEqual:@"opaque-fixture-value"] || error)return 40+selected;
    if(options[(__bridge id)kSecAttrAccessible])return 50+selected;
    if(selected==7 && !options[(__bridge id)kSecAttrAccessControl])return 60+selected;
    printf("CASE %d PASS public=%d native_reads=%d check=%d\n",
        selected,publicCalls,privateCalls,expectedCheck?1:0);
    return 0;
}
int main(void)
{
    @autoreleasepool {
        if(rw_acd_install_kc_read_hooks()!=2)return 2;
        if(rw_acd_is_auth_kc_error([NSError errorWithDomain:@"NativeReader" code:-25308 userInfo:nil]))return 3;
        for(int i=1;i<=7;i++){int code=one_case(i);if(code)return code;}
        printf("{\"account_read_tests\":7,\"status\":\"passed\"}\n");
    }
    return 0;
}
'''
target=args.work/'account-read-test.m'
target.write_text(headers+sanitize+readers+fixture)
clang=subprocess.check_output(['xcrun','--sdk','macosx','--find','clang'],text=True).strip()
sdk=subprocess.check_output(['xcrun','--sdk','macosx','--show-sdk-path'],text=True).strip()
binary=args.work/'account-read-test'
subprocess.run([clang,'-isysroot',sdk,'-O2','-fobjc-arc','-framework','Foundation',str(target),'-o',str(binary)],check=True)
subprocess.run([str(binary)],check=True,timeout=60)

