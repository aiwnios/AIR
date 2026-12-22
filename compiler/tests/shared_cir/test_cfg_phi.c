#include "air/cir_cfg_phi.h"
#include <stdlib.h>

#define CHECK(x) do { if (!(x)) abort(); } while (0)

static AirCirCfgDiamond graph(void) {
  AirCirCfgDiamond g={0};
  CHECK(air_cir_cfg_value(&g,1,100,2,AIR_CIR_CFG_TRUTH)==1);
  CHECK(air_cir_cfg_value(&g,3,200,12,AIR_CIR_CFG_I64)==2);
  CHECK(air_cir_cfg_block(&g,1,1,4,AIR_CIR_CFG_BRANCH,1,4,2));
  CHECK(air_cir_cfg_block(&g,2,5,8,AIR_CIR_CFG_JUMP,0,3,0));
  CHECK(air_cir_cfg_block(&g,3,9,13,AIR_CIR_CFG_RETURN,2,0,0));
  CHECK(air_cir_cfg_block(&g,4,14,20,AIR_CIR_CFG_JUMP,0,3,0));
  CHECK(air_cir_cfg_finish(&g));
  return g;
}

static AirCirPhi capture(void) {
  /* No source graph, address or borrowed buffer survives this function. */
  AirCirCfgDiamond g=graph();
  AirCirPhi out={0};
  AirCirPhiRef a={171,6,7,2,AIR_CIR_CFG_I64}, b={272,18,19,4,AIR_CIR_CFG_I64};
  AirCirPhiRef r={373,11,11,3,AIR_CIR_CFG_I64};
  CHECK(!air_cir_phi_build(&out,&g,0,a,b,r)&&!out.ready);
  CHECK(air_cir_phi_build(&out,&g,12,a,b,r));
  CHECK(!air_cir_phi_build(&out,&g,12,a,b,r));
  return out;
}

static AirCirPhiGroup group_capture(void) {
  AirCirCfgDiamond g=graph();
  AirCirPhiInput in[2]={
    {12, {{171,5,7,2,AIR_CIR_CFG_I64}, {272,17,19,4,AIR_CIR_CFG_I64}},
     {373,11,11,3,AIR_CIR_CFG_I64}, {{0}},0},
    {13, {{171,5,6,2,AIR_CIR_CFG_I64}, {274,16,18,4,AIR_CIR_CFG_I64}},
     {374,10,10,3,AIR_CIR_CFG_I64}, {{0}},0}
  };
  AirCirPhiGroup p={0};
  CHECK(!air_cir_phi_group_build(&p,&g,in,0)&&p.count==0);
  CHECK(!air_cir_phi_group_build(&p,&g,in,AIR_CIR_PHI_MAX_HOMES+1)&&p.count==0);
  AirCirPhiInput saved=in[1];
  in[1].in[0].access=7; /* different homes cannot bind one write site */
  CHECK(!air_cir_phi_group_build(&p,&g,in,2)&&p.count==0&&p.phi[0].home==0);
  in[1]=saved; in[1].home=12;
  CHECK(!air_cir_phi_group_build(&p,&g,in,2)&&p.count==0);
  in[1]=saved; in[1].result.value=in[0].result.value;
  CHECK(!air_cir_phi_group_build(&p,&g,in,2)&&p.count==0);
  in[1]=saved; in[1].in[1].type=AIR_CIR_CFG_TRUTH;
  CHECK(!air_cir_phi_group_build(&p,&g,in,2)&&p.count==0);
  in[1]=saved;
  CHECK(air_cir_phi_input_read(&in[1],(AirCirPhiRef){200,12,12,3,AIR_CIR_CFG_I64}));
  CHECK(!air_cir_phi_input_read(&in[1],(AirCirPhiRef){376,12,12,3,AIR_CIR_CFG_I64}));
  in[1].more[0].value=in[0].result.value;
  CHECK(!air_cir_phi_group_build(&p,&g,in,2)&&p.count==0);
  in[1].more[0].value=in[0].in[0].value;
  CHECK(!air_cir_phi_group_build(&p,&g,in,2)&&p.count==0);
  in[1].more[0].value=200;
  CHECK(air_cir_phi_group_build(&p,&g,in,2)&&p.count==2);
  CHECK(!air_cir_phi_group_build(&p,&g,in,1)&&p.count==2);
  return p;
}

static void check_group(void) {
  AirCirPhiGroup p=group_capture();
  AirCirPhiAccess use={.identity=90,.source=333};
  unsigned slot=61;
  CHECK(!air_cir_phi_group_access(&p,2,12,6,171,&slot,&use));
  CHECK(!air_cir_phi_group_access(&p,2,13,7,171,&slot,&use));
  CHECK(slot==61&&use.identity==90&&use.source==333);
  CHECK(air_cir_phi_group_access(&p,2,13,6,171,&slot,&use));
  CHECK(slot==1&&use.op==AIR_VSET&&use.type==AIR_I64&&use.identity==2);
  CHECK(air_cir_phi_group_access(&p,3,13,10,374,&slot,&use));
  CHECK(slot==1&&use.op==AIR_VGET&&use.identity==3);
  CHECK(air_cir_phi_group_access(&p,3,12,11,373,&slot,&use));
  CHECK(slot==0&&use.op==AIR_VGET&&use.identity==3);
  CHECK(!air_cir_phi_group_access(&p,3,13,12,374,&slot,&use));
  CHECK(slot==0&&use.source==373);
  CHECK(air_cir_phi_group_access(&p,3,13,12,200,&slot,&use));
  CHECK(slot==1&&use.op==AIR_VGET&&use.identity==3&&use.source==200);
  p.nmore[1]=AIR_CIR_PHI_EXTRA_READS+1;
  CHECK(!air_cir_phi_group_access(&p,3,13,10,374,&slot,&use));
  CHECK(slot==1&&use.source==200);
  p.count=AIR_CIR_PHI_MAX_HOMES+1;
  CHECK(!air_cir_phi_group_access(&p,3,12,11,373,&slot,&use));
}

static void check_widths(void) {
  CHECK(air_cir_phi_integer_kind(1,1)==AIR_CIR_PHI_I8);
  CHECK(air_cir_phi_integer_kind(2,1)==AIR_CIR_PHI_I16);
  CHECK(air_cir_phi_integer_kind(4,1)==AIR_CIR_PHI_I32);
  CHECK(air_cir_phi_integer_kind(8,1)==AIR_CIR_CFG_I64);
  CHECK(!air_cir_phi_integer_kind(3,1)&&!air_cir_phi_storage_bytes(AIR_CIR_CFG_TRUTH));
  CHECK(!air_cir_phi_frame_disjoint(3,AIR_CIR_PHI_I32,8,AIR_CIR_PHI_I32));
  CHECK(!air_cir_phi_frame_disjoint(6,AIR_CIR_PHI_I32,8,AIR_CIR_PHI_I32));
  CHECK(!air_cir_phi_frame_disjoint(8,AIR_CIR_PHI_I32,5,AIR_CIR_PHI_I8));
  CHECK(air_cir_phi_frame_disjoint(8,AIR_CIR_PHI_I32,4,AIR_CIR_PHI_I16));
  CHECK(air_cir_phi_frame_disjoint(5,AIR_CIR_PHI_I8,8,AIR_CIR_PHI_I16));
  AirCirCfgDiamond g=graph();
  AirCirPhiGroup p={0};
  AirCirPhiInput in={.home=12,
    .in={{171,6,7,2,AIR_CIR_PHI_I16},{272,18,19,4,AIR_CIR_PHI_I8}},
    .result={373,11,11,3,AIR_CIR_PHI_I16}};
  CHECK(!air_cir_phi_group_build(&p,&g,&in,1)&&p.count==0);
  in.in[1].type=AIR_CIR_PHI_I16;
  CHECK(!air_cir_phi_input_read(&in,(AirCirPhiRef){200,12,12,3,AIR_CIR_PHI_I32}));
  CHECK(air_cir_phi_input_read(&in,(AirCirPhiRef){200,12,12,3,AIR_CIR_PHI_I16}));
  in.more[0].type=AIR_CIR_PHI_I32;
  CHECK(!air_cir_phi_group_build(&p,&g,&in,1)&&p.count==0);
  in.more[0].type=AIR_CIR_PHI_I16;
  CHECK(air_cir_phi_group_build(&p,&g,&in,1)&&p.count==1);
  AirCirPhiAccess use={0};
  unsigned slot=61;
  CHECK(air_cir_phi_group_access(&p,3,12,12,200,&slot,&use));
  CHECK(slot==0&&use.kind==AIR_CIR_PHI_I16&&use.type==AIR_I64&&use.op==AIR_VGET);
  CHECK(air_cir_phi_integer_kind(8,0)==AIR_CIR_PHI_U64);
  CHECK(!air_cir_phi_integer_kind(4,2));
  p=(AirCirPhiGroup){0};
  in.in[0].type=in.result.type=in.more[0].type=AIR_CIR_PHI_U16;
  CHECK(!air_cir_phi_group_build(&p,&g,&in,1)&&p.count==0); /* signedness mismatch */
  in.in[1].type=AIR_CIR_PHI_U16;
  CHECK(air_cir_phi_group_build(&p,&g,&in,1)&&p.count==1);
  CHECK(air_cir_phi_group_access(&p,3,12,12,200,&slot,&use));
  CHECK(slot==0&&use.kind==AIR_CIR_PHI_U16&&use.type==AIR_U64&&use.op==AIR_VGET);
}

int main(void) {
  check_group();
  check_widths();
  AirCirPhi phi=capture();
  AirCirPhiAccess use={.identity=90,.source=333};
  CHECK(!air_cir_phi_access(&phi,4,12,19,171,&use));
  CHECK(!air_cir_phi_access(&phi,4,11,19,272,&use));
  CHECK(!air_cir_phi_access(&phi,4,12,20,272,&use));
  CHECK(!air_cir_phi_access(&phi,2,12,19,272,&use));
  CHECK(use.identity==90&&use.source==333);
  CHECK(air_cir_phi_access(&phi,4,12,19,272,&use));
  CHECK(use.op==AIR_VSET&&use.type==AIR_I64&&use.identity==1);
  CHECK(air_cir_phi_access(&phi,2,12,7,171,&use));
  CHECK(use.op==AIR_VSET&&use.identity==2);
  CHECK(air_cir_phi_access(&phi,3,12,11,373,&use));
  CHECK(use.op==AIR_VGET&&use.identity==3);
  CHECK(!air_cir_phi_access(&phi,3,12,11,373,0));

  for(unsigned i=0;i<14;i++){
    AirCirCfgDiamond g=graph();
    AirCirPhi p={0};
    AirCirPhiRef a={171,6,7,2,AIR_CIR_CFG_I64},b={272,18,19,4,AIR_CIR_CFG_I64};
    AirCirPhiRef r={373,11,11,3,AIR_CIR_CFG_I64};
    switch(i){
    case 0:a.type=AIR_CIR_CFG_TRUTH;break;
    case 1:r.type=AIR_CIR_CFG_TRUTH;break;
    case 2:b.value=0;break;
    case 3:b.owner=2;break;
    case 4:a.definition=4;break;
    case 5:a.definition=7;break;
    case 6:b.access=21;break;
    case 7:r.owner=1;break;
    case 8:r.access=13;break;
    case 9:r.definition=10;break;
    case 10:g.finished=0;break;
    case 11:g.yes[1]=2;break;
    case 12:r.value=a.value;break;
    case 13:r.access=a.access;break;
    }
    CHECK(!air_cir_phi_build(&p,&g,12,a,b,r)&&!p.ready);
    CHECK(!air_cir_phi_access(&p,3,12,11,373,&use));
  }
  return 0;
}
