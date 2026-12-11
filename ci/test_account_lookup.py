#!/usr/bin/env python3
"""Reproduce the account-cache recursion and exercise native promise forwarding."""
import argparse
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[1]

HEADERS = r'''
#import <Foundation/Foundation.h>
#import <objc/runtime.h>
#import <objc/message.h>
#include <stdio.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
@interface ACAccount : NSObject
@end
@implementation ACAccount
@end
@interface AMSPromise : NSObject
@property(nonatomic,strong) id value;
@property(nonatomic,strong) NSError *error;
+ (instancetype)promiseWithResult:(id)value;
- (id)resultWithError:(NSError *__autoreleasing *)error;
@end
@implementation AMSPromise
+ (instancetype)promiseWithResult:(id)value {
    AMSPromise *promise=[self new]; promise.value=value; return promise;
}
- (id)resultWithError:(NSError *__autoreleasing *)error {
    if(error)*error=self.error; return self.value;
}
@end
'''

FIXTURE = r'''
static id cachedAccount;
static AMSPromise *nativeReply;
static id requestedMedia;
static BOOL requestedUpdate;
static int publicCalls, nativeCalls, recursionDepth;
static id observedMedia;
static BOOL observedUpdate;
static SEL observedSelector;
@interface FixtureAccountStore : NSObject
- (id)ams_localiTunesAccount;
- (id)_ams_localiTunesAccountForAccountMediaType:(id)media updateStorefront:(BOOL)update;
@end
@implementation FixtureAccountStore
- (id)ams_localiTunesAccount {
    ++publicCalls;
    if(++recursionDepth>24)
        @throw [NSException exceptionWithName:@"FixtureObservedRecursion" reason:@"bounded negative control" userInfo:nil];
    @try {
        if(cachedAccount)return cachedAccount;
        id promise=[self _ams_localiTunesAccountForAccountMediaType:requestedMedia updateStorefront:requestedUpdate];
        return [promise resultWithError:NULL];
    } @finally { --recursionDepth; }
}
- (id)_ams_localiTunesAccountForAccountMediaType:(id)media updateStorefront:(BOOL)update {
    ++nativeCalls; observedMedia=media; observedUpdate=update; observedSelector=_cmd;
    return nativeReply;
}
@end
static void reset(void) {
    publicCalls=nativeCalls=recursionDepth=0;
    observedMedia=nil; observedUpdate=NO; observedSelector=NULL; cachedAccount=nil;
    requestedMedia=@"store"; requestedUpdate=YES;
}
static void check(BOOL ok,const char *message) {
    if(!ok){fprintf(stderr,"FAIL %s\n",message);exit(1);}
}
static id lookup(FixtureAccountStore *store,id media,BOOL update) {
    return [store _ams_localiTunesAccountForAccountMediaType:media updateStorefront:update];
}
int main(int argc,char **argv) {
    @autoreleasepool {
        BOOL negative=argc==2 && strcmp(argv[1],"negative")==0;
        Method method=class_getInstanceMethod([FixtureAccountStore class],
            @selector(_ams_localiTunesAccountForAccountMediaType:updateStorefront:));
        orig_acct_for_media=(id(*)(id,SEL,id,BOOL))method_getImplementation(method);
        method_setImplementation(method,(IMP)hook_acct_for_media);
        FixtureAccountStore *store=[FixtureAccountStore new];
        ACAccount *account=[ACAccount new], *other=[ACAccount new];
        reset();nativeReply=[AMSPromise promiseWithResult:account];
        if(negative) {
            @try { (void)[store ams_localiTunesAccount]; }
            @catch(NSException *error) {
                check([error.name isEqualToString:@"FixtureObservedRecursion"] &&
                    publicCalls>24 && nativeCalls==0,"negative control must reproduce the observed cycle");
                puts("NEGATIVE_CONTROL_PASS old top-level/media lookup recursion reproduced before any native call");
                return 0;
            }
            check(NO,"old implementation did not reproduce the historical cycle");
        }
        check([store ams_localiTunesAccount]==account && publicCalls==1 && nativeCalls==1,
              "cache miss must finish through one original native lookup");
        check(observedMedia==requestedMedia && observedUpdate==requestedUpdate &&
              observedSelector==@selector(_ams_localiTunesAccountForAccountMediaType:updateStorefront:),
              "receiver selector and request arguments must survive forwarding");
        puts("CASE 1 PASS cache-miss cookie lookup terminates and preserves the native account");

        reset();cachedAccount=other;nativeReply=[AMSPromise promiseWithResult:account];
        id reply=lookup(store,@"books",NO);
        check(reply==nativeReply && [reply resultWithError:NULL]==account &&
            nativeCalls==1 && publicCalls==0 && [observedMedia isEqual:@"books"] && !observedUpdate,
            "an explicit media request must not be replaced by the cached account from another media type");
        puts("CASE 2 PASS media-specific account and update-storefront flag preserved");

        reset();nativeReply=[AMSPromise promiseWithResult:nil];
        NSError *failure=[NSError errorWithDomain:@"NativeAccountFailure" code:-7001 userInfo:nil];
        nativeReply.error=failure;reply=lookup(store,@"store",YES);NSError *observed=nil;
        check(reply==nativeReply && [reply resultWithError:&observed]==nil && observed==failure && nativeCalls==1,
            "the original failed promise must carry its original error");
        puts("CASE 3 PASS native failed promise and error identity preserved");

        reset();nativeReply=nil;reply=lookup(store,nil,NO);
        check(reply==nil && nativeCalls==1 && publicCalls==0 && observedMedia==nil && !observedUpdate,
            "nil media and nil native result must be forwarded without a replacement promise");
        puts("CASE 4 PASS nil arguments and absent native result preserved");

        reset();nativeReply=[AMSPromise promiseWithResult:nil];reply=lookup(store,@"store",YES);
        check(reply==nativeReply && [reply resultWithError:NULL]==nil,"pending promise identity");
        nativeReply.value=account;
        check([reply resultWithError:NULL]==account && nativeCalls==1,"deferred completion remains visible");
        puts("CASE 5 PASS deferred native completion is retained");

        for(NSNumber *flag in @[@NO,@YES]) {
            reset();nativeReply=[AMSPromise promiseWithResult:other];
            check(lookup(store,@"video",flag.boolValue)==nativeReply && nativeCalls==1 &&
                observedUpdate==flag.boolValue && publicCalls==0,"sequential request state");
        }
        puts("CASE 6 PASS sequential native queries remain independent");
        check(!class_getInstanceMethod([ACAccount class],sel_registerName("continueWithBlock:")) &&
              !class_getInstanceMethod([ACAccount class],sel_registerName("thenWithBlock:")),
              "account classes must not be modified to impersonate promises");
        puts("CASE 7 PASS ACAccount runtime contract remains intact");
        puts("{\"account_lookup_tests\":7,\"status\":\"passed\"}");
    }
    return 0;
}
'''


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--work', type=Path, required=True)
    work = parser.parse_args().work.resolve()
    work.mkdir(parents=True, exist_ok=True)
    source = (ROOT / 'userland/libNezhaStore27.m').read_text()
    start = source.index('/* BEGIN NEZHA_ACCOUNT_MEDIA_LOOKUP')
    end = source.index('/* END NEZHA_ACCOUNT_MEDIA_LOOKUP */', start)
    production = source[start:end]
    baseline = (ROOT / 'ci/fixtures/account_lookup_before.m').read_text()
    start = source.index('typedef enum {\n\tRW_LOCAL_ACCT_PASSTHROUGH')
    end = source.index('static inline bool\nrw_kbsync_sanitize_hw_guid', start)
    baseline = source[start:end] + baseline
    sdk = subprocess.check_output(['xcrun', '--sdk', 'macosx', '--show-sdk-path'], text=True).strip()
    clang = subprocess.check_output(['xcrun', '--sdk', 'macosx', '--find', 'clang'], text=True).strip()
    for label, text in [('negative', baseline), ('fixed', production)]:
        path = work / (label + '.m')
        path.write_text(HEADERS + text + FIXTURE)
        binary = work / label
        subprocess.run([clang, '-isysroot', sdk, '-O2', '-fobjc-arc', '-I', str(ROOT / 'userland'),
                        '-framework', 'Foundation', str(path), '-o', str(binary)], check=True)
        subprocess.run([str(binary), label], check=True, timeout=20)


if __name__ == '__main__':
    main()
