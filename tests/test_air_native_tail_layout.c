/* AMD64 System V default-layout snapshot from 948aa1b1798f. These public
 * IR descriptors are embedded/allocated by existing C producers. Consume
 * padding for optional C metadata rather than shifting old members.
 * Experimental E2K builds add their own conditional AirFunction members. */
#include "air/ir.h"
#include <stddef.h>
#include <string.h>
#if defined(__linux__) && defined(__x86_64__) && !defined(__ILP32__)
#define FIELD(T,member,offset) _Static_assert(offsetof(T,member)==offset,#T "." #member)
#define SHAPE(T,bytes,alignment) _Static_assert(sizeof(T)==bytes && _Alignof(T)==alignment,#T " layout")
SHAPE(AirCall,56,4);
FIELD(AirCall,musttail,39);
FIELD(AirCall,x64_preserve_none,49);
FIELD(AirCall,arg_start,0);
FIELD(AirCall,nargs,4);
FIELD(AirCall,ret_f64,8);
FIELD(AirCall,is_vararg,9);
FIELD(AirCall,is_short,10);
FIELD(AirCall,has_vargc_val,11);
FIELD(AirCall,frame_read_only,12);
FIELD(AirCall,mem_read_only,13);
FIELD(AirCall,is_self_tail,14);
FIELD(AirCall,is_sibling_tail,15);
FIELD(AirCall,short_data_idx,16);
FIELD(AirCall,vargc_imm,20);
FIELD(AirCall,vargc_val,24);
FIELD(AirCall,sysv_ret_abi,28);
FIELD(AirCall,sysv_ret_offset,32);
FIELD(AirCall,x64_skip_rax_setup,36);
FIELD(AirCall,x64_ms_abi,37);
FIELD(AirCall,x64_tls_gd,38);
FIELD(AirCall,tls_gd_data_idx,40);
FIELD(AirCall,vararg_fixed,44);
FIELD(AirCall,ipra_valid,48);
FIELD(AirCall,ipra_clob_gpr,50);
FIELD(AirCall,ipra_clob_xmm,52);
#if !(AIR_EXPERIMENTAL_E2K_SSA || AIR_EXPERIMENTAL_E2K_UNROLL || AIR_EXPERIMENTAL_E2K_PACKED)
SHAPE(AirFunction,552,8);
FIELD(AirFunction,c_preserve_none,167);
FIELD(AirFunction,v,0);
FIELD(AirFunction,nv,8);
FIELD(AirFunction,vcap,12);
FIELD(AirFunction,block,16);
FIELD(AirFunction,nb,24);
FIELD(AirFunction,bcap,28);
FIELD(AirFunction,switches,32);
FIELD(AirFunction,nswitches,40);
FIELD(AirFunction,switchcap,44);
FIELD(AirFunction,switch_cases,48);
FIELD(AirFunction,nswitch_cases,56);
FIELD(AirFunction,switch_casecap,60);
FIELD(AirFunction,vars,64);
FIELD(AirFunction,nvars,72);
FIELD(AirFunction,varcap,76);
FIELD(AirFunction,calls,80);
FIELD(AirFunction,ncalls,88);
FIELD(AirFunction,callcap,92);
FIELD(AirFunction,call_args,96);
FIELD(AirFunction,ncall_args,104);
FIELD(AirFunction,call_argcap,108);
FIELD(AirFunction,asms,112);
FIELD(AirFunction,nasms,120);
FIELD(AirFunction,asmcap,124);
FIELD(AirFunction,param_f64,128);
FIELD(AirFunction,param_restrict,136);
FIELD(AirFunction,param_stack,144);
FIELD(AirFunction,argc,152);
FIELD(AirFunction,param_cap,156);
FIELD(AirFunction,ret_f64,160);
FIELD(AirFunction,sysv_ret_abi,164);
FIELD(AirFunction,c_void_result,165);
FIELD(AirFunction,c_fp_literals,166);
FIELD(AirFunction,is_vararg,168);
FIELD(AirFunction,is_aot,172);
FIELD(AirFunction,enable_unroll,176);
FIELD(AirFunction,heavy_opt,177);
FIELD(AirFunction,use_avx,180);
FIELD(AirFunction,loop_idioms,184);
FIELD(AirFunction,march_explicit,185);
FIELD(AirFunction,loop_vectorize,186);
FIELD(AirFunction,loop_vectorize_unroll,187);
FIELD(AirFunction,loop_vectorize_max_values,188);
FIELD(AirFunction,loop_vectorize_max_loops,190);
FIELD(AirFunction,loop_vectorize_max_total,192);
FIELD(AirFunction,x64_skip_rax_setup,194);
FIELD(AirFunction,x64_icache_entry_align,195);
FIELD(AirFunction,x64_opt_flags,196);
FIELD(AirFunction,native_schedule_full,200);
FIELD(AirFunction,x64_select,201);
FIELD(AirFunction,x64_icache_tuning,202);
FIELD(AirFunction,x64_opt_stats,208);
FIELD(AirFunction,x64_cfi,216);
FIELD(AirFunction,x64_cfi_context,224);
FIELD(AirFunction,x64_debug,232);
FIELD(AirFunction,x64_debug_context,240);
FIELD(AirFunction,x64_place_raw,248);
FIELD(AirFunction,x64_place_raw_context,256);
FIELD(AirFunction,x64_frame_base_disp,264);
FIELD(AirFunction,x64_clob_valid,268);
FIELD(AirFunction,x64_clob_gpr,270);
FIELD(AirFunction,x64_clob_xmm,272);
FIELD(AirFunction,x64_gnu_setjmp,274);
FIELD(AirFunction,x64_realign_rsp,275);
FIELD(AirFunction,x64_no_sse,276);
FIELD(AirFunction,x64_no_x87,277);
FIELD(AirFunction,use_cfg_analysis,278);
FIELD(AirFunction,cir_frame_private,279);
FIELD(AirFunction,target_features,280);
FIELD(AirFunction,has_setjmp,282);
FIELD(AirFunction,e2k_code_page_offset,284);
FIELD(AirFunction,frame_size,288);
FIELD(AirFunction,neg_span,292);
FIELD(AirFunction,extra_frame,296);
FIELD(AirFunction,npins,300);
FIELD(AirFunction,pin_regs,304);
FIELD(AirFunction,bc_base,432);
FIELD(AirFunction,bc_span,440);
FIELD(AirFunction,bc_shadow,448);
FIELD(AirFunction,bc_fail_fn,456);
FIELD(AirFunction,e2k_stats,464);
FIELD(AirFunction,e2k_blocks,472);
FIELD(AirFunction,e2k_opt_flags,480);
FIELD(AirFunction,skip_verify,484);
FIELD(AirFunction,block_counts,488);
FIELD(AirFunction,branch_prob,496);
FIELD(AirFunction,cir_hazard_certs,504);
FIELD(AirFunction,ncir_hazard_certs,512);
FIELD(AirFunction,e2k_ssa_flags,516);
FIELD(AirFunction,e2k_unroll_factor,517);
FIELD(AirFunction,e2k_packed_banks,518);
FIELD(AirFunction,e2k_packed_bulk,519);
FIELD(AirFunction,e2k_packed_private,520);
FIELD(AirFunction,abi_profile,528);
FIELD(AirFunction,features,536);
FIELD(AirFunction,source_hints,544);
#endif
SHAPE(AirCallArg,16,4);
FIELD(AirCallArg,val,0);
FIELD(AirCallArg,is_f64,4);
FIELD(AirCallArg,on_stack,8);
SHAPE(AirStackArg,8,4);
FIELD(AirStackArg,size,0);
FIELD(AirStackArg,align,4);
#undef FIELD
#undef SHAPE
#endif
int main(void){
  AirCall c;
  memset(&c,0xa5,sizeof c);
  air_call_init(&c);
  return c.musttail!=0 || c.x64_preserve_none!=0;
}
