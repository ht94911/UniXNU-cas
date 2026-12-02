#pragma once
#include <openssl/sha.h>
typedef SHA_CTX SHA1_CTX;
#define SHA1Init(c) SHA1_Init(c)
#define SHA1Update(c,p,n) SHA1_Update(c,p,n)
#define SHA1Final(p,c) SHA1_Final(p,c)
