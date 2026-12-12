#!/usr/bin/env python3
"""Run the real local GSA JSON method with fixture-only cryptographic inputs."""
from pathlib import Path
import argparse
import hashlib
import json
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
PREFIX = r'''
#import <Foundation/Foundation.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdarg.h>
#include <string>
#include <memory>
#include <stdexcept>
#include <ctime>
#define RW_ANI_DEFAULT_RINFO "84215040"
static void rw_log(const char *format,...) { (void)format; }
static NSString *rw_safe_nsstr(const char *value,NSString *fallback) { return value ? [NSString stringWithUTF8String:value] : fallback; }
static std::string iso_utc_now(void) { return "2026-12-13T00:00:00Z"; }
namespace apple_auth { static uint64_t time_counter(time_t time) { return (uint64_t)time/30; } }
struct FixtureProfile {
    bool throw_otp=false; uint64_t observed_counter=0;
    std::string machine_id_header(void) { return "synthetic-mid"; }
    std::string otp_header(uint64_t counter) { observed_counter=counter; if(throw_otp) throw std::runtime_error("fixture-otp-error"); return "synthetic-otp"; }
};
struct FixtureState {
    pthread_mutex_t mu=PTHREAD_MUTEX_INITIALIZER;
    std::unique_ptr<FixtureProfile> profile=std::make_unique<FixtureProfile>();
    std::string device_id="A1B2C3D4-E5F6-47A8-9123-456789ABCDEF";
    std::string local_user_hash="synthetic-lu",routing_info="42",store_guid="unchanged-store-guid";
    bool ready=true,last_force=true; unsigned provision_calls=0;
    bool provision_locked(bool force) { ++provision_calls; last_force=force; return ready; }
'''
FIXTURE = r'''
static unsigned checks,cases;
static void check(bool value,const char *reason) { ++checks; if(!value){fprintf(stderr,"FAIL %s\n",reason);exit(1);} }
static void passed(const char *name) { ++cases;printf("CASE %u PASS %s\n",cases,name); }
static NSDictionary *json(const std::string &value) { return value.empty()?nil:[NSJSONSerialization JSONObjectWithData:[NSData dataWithBytes:value.data() length:value.size()] options:0 error:nil]; }
static id request(NSDictionary *source) {
    NSMutableDictionary *cpd=[source mutableCopy],*headers=[source mutableCopy];
    cpd[@"X-Mme-Device-Id"]=headers[@"X-Mme-Device-Id"]=@"native-device-id-00000001";
    return @{@"cpd":cpd,@"kAppleIDAuthSupportAdditionalHeaders":headers};
}
static void reset_pair(void) {
    pthread_mutex_lock(&g_srp_local_identity_mu);
    g_srp_local_identity_uuid=nil;g_srp_local_identity_samples=nil;g_srp_local_identity_changed=NO;
    pthread_mutex_unlock(&g_srp_local_identity_mu);
}
int main(void){@autoreleasepool{
    FixtureState state; auto original_profile=state.profile.get();
    auto original_id=state.device_id,original_lu=state.local_user_hash,original_guid=state.store_guid;
    NSDictionary *source=json(state.build_headers_json(false));
    check(source.count==8,"existing seven GSA fields plus the profile device field");
    check([source[@"X-Mme-Device-Id"] isEqual:@"A1B2C3D4-E5F6-47A8-9123-456789ABCDEF"],"existing profile UUID serialized");
    check([source[@"X-Apple-I-MD-M"] isEqual:@"synthetic-mid"]&&[source[@"X-Apple-I-MD"] isEqual:@"synthetic-otp"]&&[source[@"X-Apple-I-MD-LU"] isEqual:@"synthetic-lu"]&&[source[@"X-Apple-I-MD-RINFO"] isEqual:@"42"],"all paired values unchanged");
    check(source[@"X-MMe-Client-Info"]==nil&&state.provision_calls==1&&!state.last_force&&state.profile->observed_counter>0,"original local profile used without new client identity or forced provisioning");
    check(state.device_id==original_id&&state.local_user_hash==original_lu&&state.store_guid==original_guid&&state.profile.get()==original_profile,"persistent source objects unchanged");
    passed("real GSA method serializes its existing identity with the original pair");

    reset_pair();rw_srp_note_local_anisette_identity(source);id input=request(source);id output=rw_srp_parameters_with_local_adi_identity(input);
    check(output!=input&&[output[@"cpd"][@"X-Mme-Device-Id"] isEqual:source[@"X-Mme-Device-Id"]]&&[output[@"kAppleIDAuthSupportAdditionalHeaders"][@"X-Mme-Device-Id"] isEqual:source[@"X-Mme-Device-Id"]],"actual root JSON is accepted by the production consumer");
    check([input[@"cpd"][@"X-Mme-Device-Id"] isEqual:@"native-device-id-00000001"],"original native request retained");
    passed("real source output reaches the request-copy consumer with one matching pair");

    NSDictionary *again=json(state.build_headers_json(false));
    check([again[@"X-Mme-Device-Id"] isEqual:source[@"X-Mme-Device-Id"]]&&state.device_id==original_id&&state.profile.get()==original_profile,"successive calls do not generate a new identity");
    passed("successive queries retain the existing identity and profile");

    FixtureState absent;absent.profile.reset();
    check(absent.build_headers_json(false).empty()&&absent.device_id==original_id,"missing profile yields no partial source reply");
    passed("missing profile does not emit a standalone device field");
    FixtureState failed;failed.ready=false;
    check(failed.build_headers_json(false).empty()&&!failed.last_force,"provisioning failure preserves the original empty reply");
    passed("existing source failure remains an empty response");

    FixtureState exception;exception.profile->throw_otp=true;
    check(exception.build_headers_json(false).empty(),"OTP exception returns no partial reply");
    int lock=pthread_mutex_trylock(&exception.mu);check(lock==0,"source mutex released on the original exception path");if(lock==0)pthread_mutex_unlock(&exception.mu);
    passed("original exception behavior and mutex lifetime are preserved");

    reset_pair();FixtureState malformed;malformed.device_id="existing-invalid-format";NSDictionary *bad=json(malformed.build_headers_json(false));
    rw_srp_note_local_anisette_identity(bad);input=request(bad);
    check(rw_srp_parameters_with_local_adi_identity(input)==input&&g_srp_local_identity_samples.count==0&&malformed.device_id=="existing-invalid-format","invalid existing source does not trigger identity creation or request replacement");
    passed("consumer rejects an invalid existing identity without changing source state");
    printf("{\"adi_identity_source_tests\":%u,\"assertions\":%u,\"status\":\"passed\"}\n",cases,checks);
}return 0;}
'''

def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--work',type=Path,required=True)
    args=parser.parse_args();args.work.mkdir(parents=True,exist_ok=True)
    daemon=(ROOT/'userland/nezha-stored.mm').read_text()
    start=daemon.index('\tstd::string build_headers_json(bool force_reprovision) {')
    end=daemon.index('\n\tbool provision_store_locked(',start)
    method=daemon[start:end]
    library=(ROOT/'userland/libNezhaStore27.m').read_text();production=''
    for marker in ('NEZHA_SRP_REQUEST_METADATA','NEZHA_SRP_LOCAL_ADI_IDENTITY'):
        first=library.index('/* BEGIN '+marker);last=library.index('/* END '+marker+' */',first)+len('/* END '+marker+' */')
        production+=library[first:last]+'\n'
    target=args.work/'adi-identity-source-test.mm';binary=args.work/'adi-identity-source-test'
    target.write_text(PREFIX+method+'\n};\n'+production+FIXTURE)
    sdk=subprocess.check_output(['xcrun','--sdk','macosx','--show-sdk-path'],text=True).strip()
    clang=subprocess.check_output(['xcrun','--sdk','macosx','--find','clang++'],text=True).strip()
    subprocess.run([clang,'-isysroot',sdk,'-std=c++20','-O2','-fobjc-arc','-fblocks','-framework','Foundation',str(target),'-o',str(binary)],check=True,timeout=90)
    run=subprocess.run([str(binary)],text=True,capture_output=True,timeout=30)
    sys.stdout.write(run.stdout);sys.stderr.write(run.stderr);run.check_returncode()
    reports=[json.loads(line) for line in run.stdout.splitlines() if line.startswith('{')]
    assert len(reports)==1 and reports[0]['adi_identity_source_tests']==7 and reports[0]['status']=='passed'
    reports[0].update(source_method_sha256=hashlib.sha256(method.encode()).hexdigest(),daemon_source_sha256=hashlib.sha256(daemon.encode()).hexdigest())
    (args.work/'result.json').write_text(json.dumps(reports[0],indent=2)+'\n')
if __name__=='__main__':main()
