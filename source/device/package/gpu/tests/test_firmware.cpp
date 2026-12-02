/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host-only: exercise the actual pre-MMIO parser with real pinned resources. */
#include "NezhaGpuFirmware.h"
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <vector>

static void rejected(const std::vector<uint8_t> &pack, size_t capacity, int expected=-1)
{
    NezhaGpuFirmwareView view{{reinterpret_cast<const uint8_t *>(1),nullptr,nullptr},{1,2,3}};
    const int result=nezha_gpu_firmware_validate(pack.data(),capacity,&view);
    assert(result!=NezhaGpuFirmwareOK);
    if(expected>=0)assert(result==expected);
    for(unsigned i=0;i<3;++i)assert(!view.data[i] && !view.bytes[i]);
}

static void put64(std::vector<uint8_t> &pack,size_t offset,uint64_t value)
{
    for(unsigned i=0;i<8;++i)pack[offset+i]=uint8_t(value>>(8*i));
}

int main(int argc,char **argv)
{
    assert(argc==2);
    std::ifstream input(argv[1],std::ios::binary);
    assert(input);
    const std::vector<uint8_t> original((std::istreambuf_iterator<char>(input)),{});
    NezhaGpuFirmwareView view{};
    assert(nezha_gpu_firmware_validate(original.data(),original.size(),&view)==NezhaGpuFirmwareOK);
    assert(view.bytes[0]==112570 && view.bytes[1]==121172 && view.bytes[2]==12288);
    assert(view.data[0]==original.data()+4096);
    assert(nezha_gpu_firmware_validate(nullptr,original.size(),&view)==NezhaGpuFirmwareMissing);
    assert(nezha_gpu_firmware_validate(original.data(),original.size(),nullptr)==NezhaGpuFirmwareHeader);
    for(size_t capacity:{size_t(0),size_t(15),original.size()-1,original.size()+1})rejected(original,capacity);
    rejected(std::vector<uint8_t>(original.size()),original.size(),NezhaGpuFirmwareMissing);
    for(size_t offset:{size_t(0),size_t(8),size_t(12),size_t(16),size_t(47),size_t(512),size_t(520),size_t(524)}) {
        auto corrupt=original;corrupt[offset]^=1;rejected(corrupt,corrupt.size());
    }
    for(uint64_t value:{uint64_t(0),uint64_t(4095),uint64_t(262145),UINT64_MAX}) {
        auto corrupt=original;put64(corrupt,528,value);rejected(corrupt,corrupt.size(),NezhaGpuFirmwareRange);
    }
    for(unsigned entry=0;entry<3;++entry) {
        for(uint64_t value:{uint64_t(0),uint64_t(4095),uint64_t(262144),UINT64_MAX}) {
            auto corrupt=original;put64(corrupt,16+entry*64+48,value);rejected(corrupt,corrupt.size(),NezhaGpuFirmwareRange);
        }
        for(uint64_t value:{uint64_t(0),uint64_t(7),uint64_t(262144),UINT64_MAX}) {
            auto corrupt=original;put64(corrupt,16+entry*64+56,value);rejected(corrupt,corrupt.size(),NezhaGpuFirmwareRange);
        }
        auto corrupt=original;corrupt[544+entry*32]^=0x80;rejected(corrupt,corrupt.size(),NezhaGpuFirmwareDigest);
    }
    assert(nezha_gpu_firmware_validate(original.data(),original.size(),&view)==NezhaGpuFirmwareOK);
    uint32_t random=0x84027;
    for(unsigned iteration=0;iteration<300;++iteration) {
        random=random*1664525u+1013904223u;
        const unsigned entry=random%3;
        const size_t offset=size_t(view.data[entry]-original.data())+(random/3)%view.bytes[entry];
        auto corrupt=original;corrupt[offset]^=uint8_t(1u<<(random%8));
        rejected(corrupt,corrupt.size(),NezhaGpuFirmwareDigest);
    }
    std::puts("PASS: actual firmware parser, pinned payloads, identity/bounds/overflow/digest failures; no MMIO");
}
