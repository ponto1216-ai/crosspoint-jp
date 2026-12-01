#!/usr/bin/env python3
"""Exercise production CW2017 read-only sampling and report serialization."""
import os
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
hardware = root/'freeink-sdk/libs/hardware'
wire = r'''
#pragma once
#include <array>
#include <cassert>
#include <vector>
extern unsigned long testMs;
struct WireStub {
  std::array<int,256> registers{};
  std::vector<int> reads;
  int selected=-1, writes=0, fail=-1, shortRead=-1;
  bool failAll=false;
  void beginTransmission(uint8_t addr){assert(addr==0x63);writes=0;}
  void write(uint8_t reg){assert(++writes==1);selected=reg;}
  int endTransmission(bool stop){assert(!stop && writes==1);reads.push_back(selected);++testMs;return failAll||fail==selected;}
  int requestFrom(uint8_t addr,uint8_t size,uint8_t stop){assert(addr==0x63 && size==1 && stop);++testMs;return shortRead==selected?0:1;}
  int read(){return registers[selected];}
};
inline WireStub Wire;
'''
cpp = r'''
#include <cassert>
#include <cstdio>
#include <string>
#include "util/Cw2017Diagnostics.h"
unsigned long testMs=100;
unsigned long millis(){return testMs;}
struct Report {
  std::string text;
  void printf(const char* textOnly){text+=textOnly;}
  template<typename... Args> void printf(const char* format,Args... args){
    char buf[256];std::snprintf(buf,sizeof(buf),format,args...);text+=buf;
  }
  bool has(const char* s){return text.find(s)!=std::string::npos;}
};
void reset(){
  BoardConfig::ACTIVE=BoardConfig::XTEINK_X4_CLASSIC;Wire=WireStub{};
  Wire.registers[0]=0x0d;Wire.registers[8]=0;Wire.registers[0xb]=0x80;
  Wire.registers[4]=84;Wire.registers[2]=0x32;Wire.registers[3]=0; // 4000 mV
}
int main(){
  using namespace Cw2017Diagnostics;
  reset();auto value=read();
  assert(value.supported && value.percentageKnown && value.percentage==84);
  assert(value.voltageKnown && value.millivolts==4000 && value.readMs==12);
  assert((Wire.reads==std::vector<int>{0,8,0xb,4,2,3}));
  Report good;write(good,value);
  assert(good.has("battery_read_status=ok\n") && good.has("battery_percentage=84\n"));
  assert(good.has("battery_voltage_mV=4000\n") && good.has("battery_charging=unknown\n"));
  assert(!good.has("battery_gauge_available=") && good.has("battery_external_power=unknown\n"));
  for(int soc:{0,100}){
    reset();Wire.registers[0]=0x0f;Wire.registers[4]=soc;Wire.registers[2]=Wire.registers[3]=0;
    value=read();assert(value.percentageKnown && value.percentage==soc && value.voltageKnown && value.millivolts==0);
  }
  for(int reg:{0,8,0xb,4,2,3}){
    for(bool shortRead:{false,true}){
      reset();if(shortRead)Wire.shortRead=reg;else Wire.fail=reg;
      value=read();assert(value.supported);
      assert(value.percentageKnown==(reg==2||reg==3));
      assert(value.voltageKnown==(reg!=2&&reg!=3));
      Report partial;write(partial,value);assert(partial.has("battery_read_status=partial\n"));
    }
  }
  reset();Wire.failAll=true;value=read();Report failed;write(failed,value);
  assert(!value.percentageKnown && !value.voltageKnown && value.version==-1);
  assert(failed.has("battery_read_status=failed\n") && failed.has("battery_percentage=unknown\n"));
  assert(failed.has("battery_voltage_mV=unknown\n") && !failed.has("battery_percentage=84\n"));
  for(int reg:{0,8,0xb,4}){
    reset();Wire.registers[reg]=reg==0?0xa0:reg==8?0xf0:reg==0xb?0:101;
    value=read();assert(!value.percentageKnown && value.voltageKnown);
  }
  reset();BoardConfig::ACTIVE=BoardConfig::XTEINK_X4;value=read();Report unsupported;write(unsupported,value);
  assert(!value.supported && Wire.reads.empty() && unsupported.has("battery_read_status=unsupported\n"));
  reset();value=read();assert(value.percentageKnown && value.voltageKnown); // recovery from failed sample
}
'''
with tempfile.TemporaryDirectory(prefix='yomuka-cw2017-') as folder:
    out=Path(folder);(out/'Wire.h').write_text(wire,encoding='utf-8');(out/'test.cpp').write_text(cpp,encoding='utf-8')
    subprocess.run([os.environ.get('CXX','c++'),'-std=c++17','-Wall','-Wextra','-Werror',
                    '-DFREEINK_DEVICE_X4CLASSIC=1','-I'+str(out),'-I'+str(root/'src'),
                    '-I'+str(hardware/'BoardConfig/include'),'-I'+str(hardware/'XteinkDetect/test/host/stubs'),
                    str(out/'test.cpp'),'-o',str(out/'test')],check=True)
    subprocess.run([str(out/'test')],check=True)
print('PASS: CW2017 valid/zero/partial/failure/recovery, readiness, no register writes, unknown charging/USB')
