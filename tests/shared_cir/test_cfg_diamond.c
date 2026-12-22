#include "air/cir_cfg_diamond.h"
#include <stdlib.h>

/* Keep this gate meaningful in Release CTest too. */
#define CHECK(x) do { if (!(x)) abort(); } while (0)

static AirCirCfgDiamond make(void) {
  /* No pointers to these producer arrays survive make(). The source IDs
   * are deliberately non-dense and distinct from common block/value IDs. */
  uint32_t ids[] = {4051, 9092};
  AirCirCfgDiamond g = {0};
  CHECK(!air_cir_cfg_value(&g,0,1,1,AIR_CIR_CFG_TRUTH));
  CHECK(!air_cir_cfg_value(&g,1,0,1,AIR_CIR_CFG_TRUTH));
  CHECK(!air_cir_cfg_value(&g,1,1,1,(AirCirCfgType)99));
  CHECK(air_cir_cfg_value(&g,1,ids[0],3,AIR_CIR_CFG_TRUTH)==1);
  CHECK(!air_cir_cfg_value(&g,1,ids[0],4,AIR_CIR_CFG_TRUTH));
  CHECK(air_cir_cfg_value(&g,3,ids[1],15,AIR_CIR_CFG_I64)==2);
  CHECK(!air_cir_cfg_value(&g,4,0xdead,19,AIR_CIR_CFG_I64));
  CHECK(!air_cir_cfg_block(&g,5,21,24,AIR_CIR_CFG_RETURN,2,0,0));
  CHECK(air_cir_cfg_block(&g,1,1,4,AIR_CIR_CFG_BRANCH,1,2,4));
  CHECK(!air_cir_cfg_block(&g,1,1,4,AIR_CIR_CFG_BRANCH,1,4,2));
  CHECK(air_cir_cfg_block(&g,2,6,9,AIR_CIR_CFG_JUMP,0,3,0));
  CHECK(air_cir_cfg_block(&g,3,10,16,AIR_CIR_CFG_RETURN,2,0,0));
  CHECK(air_cir_cfg_block(&g,4,17,20,AIR_CIR_CFG_JUMP,0,3,0));
  return g;
}

int main(void) {
  AirCirCfgDiamond input = make(), g = input;
  AirCirCfgExit x = {.block=91,.value=92,.source=93};
  CHECK(!air_cir_cfg_exit(&g,1,4,AIR_CIR_CFG_BRANCH,4051,&x));
  CHECK(x.block==91&&x.value==92&&x.source==93);
  CHECK(air_cir_cfg_finish(&g));
  CHECK(g.entry==1&&g.join==3);
  CHECK(!air_cir_cfg_finish(&g));
  CHECK(!air_cir_cfg_value(&g,1,8,2,AIR_CIR_CFG_TRUTH));
  CHECK(!air_cir_cfg_block(&g,2,7,9,AIR_CIR_CFG_JUMP,0,3,0));
  CHECK(!air_cir_cfg_exit(&g,1,5,AIR_CIR_CFG_BRANCH,4051,&x));
  CHECK(!air_cir_cfg_exit(&g,3,16,AIR_CIR_CFG_BRANCH,9092,&x));
  CHECK(!air_cir_cfg_exit(&g,1,4,AIR_CIR_CFG_BRANCH,9092,&x));
  CHECK(x.block==91&&x.value==92&&x.source==93);
  CHECK(air_cir_cfg_exit(&g,1,4,AIR_CIR_CFG_BRANCH,4051,&x));
  CHECK(x.block==1&&x.value==1&&x.yes==2&&x.no==4&&x.lower_exit==AIR_JNZ);
  CHECK(air_cir_cfg_exit(&g,2,9,AIR_CIR_CFG_JUMP,0,&x));
  CHECK(x.block==2&&!x.value&&x.yes==3&&!x.no&&x.lower_exit==AIR_JMP);
  CHECK(air_cir_cfg_exit(&g,3,16,AIR_CIR_CFG_RETURN,9092,&x));
  CHECK(x.block==3&&x.value==2&&!x.yes&&!x.no&&x.lower_exit==AIR_RET);
  CHECK(air_cir_cfg_exit(&g,4,20,AIR_CIR_CFG_JUMP,0,&x));
  CHECK(x.block==4&&x.yes==3);
  CHECK(!air_cir_cfg_exit(&g,0,0,AIR_CIR_CFG_JUMP,0,&x));
  CHECK(!air_cir_cfg_exit(&g,4,20,AIR_CIR_CFG_JUMP,0,0));
  g.value[0]=255;
  CHECK(!air_cir_cfg_exit(&g,1,4,AIR_CIR_CFG_BRANCH,4051,&x));
  g.value[0]=1;g.yes[0]=255;
  CHECK(!air_cir_cfg_exit(&g,1,4,AIR_CIR_CFG_BRANCH,4051,&x));
  /* Invalid routes include cyclic diamonds, shared/misordered source
   * coordinates, cross-block use, non-local order, and incompatible types. */
  for (unsigned i=0;i<9;i++) {
    g=input;
    switch(i) {
    case 0:g.no[0]=2;break;
    case 1:g.yes[1]=1;break;
    case 2:g.yes[3]=4;break;
    case 3:g.first[2]=9;break;
    case 4:g.owner[1]=2;break;
    case 5:g.order[0]=4;break;
    case 6:g.type[1]=AIR_CIR_CFG_TRUTH;break;
    case 7:g.value[2]=255;break;
    case 8:g.op[2]=0;break;
    }
    CHECK(!air_cir_cfg_finish(&g)&&!g.finished);
  }
  return 0;
}
