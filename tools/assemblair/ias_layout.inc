/* Deferred absolute .skip expressions with label differences and GNU
 * comparisons (true is all ones). Separate from the normal relocation
 * grammar: arithmetic on section-relative addresses is deliberately narrow.
 * Only replay the input if one of these rare layout expressions changes a
 * section's size. All ordinary instructions and .byte runs stay single-pass.
 */
static int layout_node(As *a, int op, int left, int right, Expr leaf) {
  if (a->nlayout_exprs >= 65536) die(a,1,"too many assembler layout expression nodes");
  EXTEND(a,layout_exprs,nlayout_exprs,clayout_exprs);
  int id=(int)a->nlayout_exprs++;
  a->layout_exprs[id]=(LayoutExpr){leaf,op,left,right};
  return id;
}
static int layout_op(char *p, unsigned *n, unsigned *prec) {
  space(&p);
  *n=1;
  switch(*p) {
    case '*': case '/': case '%': *prec=3; return *p;
    case '+': case '-': *prec=2; return *p;
    case '>': case '<': case '=': case '!':
      *prec=1;
      if(p[1]=='=') { *n=2; return 256+*p; }
      if(*p=='>'||*p=='<') return *p;
      return 0;
    default: return 0;
  }
}
static int layout_parse(As *a,char **p,unsigned min,unsigned depth) {
  if(depth>64) die(a,1,"assembler layout expression too deep");
  space(p);
  int x;
  if (take(p,'(')) {
    x=layout_parse(a,p,1,depth+1);
    expect(a,p,')');
  } else if (take(p,'-')) {
    int y=layout_parse(a,p,4,depth+1);
    int zero=layout_node(a,0,-1,-1,(Expr){-1,-1,0,0});
    x=layout_node(a,'-',zero,y,(Expr){0});
  } else if (take(p,'+')) {
    x=layout_parse(a,p,4,depth+1);
  } else {
    x=layout_node(a,0,-1,-1,primary(a,p));
  }
  for (;;) {
    unsigned n,prec=0;
    space(p);
    int op=layout_op(*p,&n,&prec);
    if(!op||prec<min) return x;
    *p+=n;
    int y=layout_parse(a,p,prec+1,depth+1);
    x=layout_node(a,op,x,y,(Expr){0});
  }
}
static uint64_t layout_count(As *a,char **p) {
  if (a->nlayout_sites==MAX_LAYOUT_SITES) die(a,1,"too many assembler layout expressions");
  int root=layout_parse(a,p,1,0);
  EXTEND(a,layout_sites,nlayout_sites,clayout_sites);
  size_t site=a->nlayout_sites++;
  a->layout_sites[site]=(LayoutSite){root,a->line};
  /* All branches stay at their exact parsed widths in this rare layout
     mode. This avoids conflating a nonlinear size change with relaxation. */
  a->no_relax=1;
  return a->layout->counts[site];
}
typedef struct { int section; uint64_t value; } LayoutValue;
static void resolve_alias(As *a,int id,unsigned hops);
static LayoutValue layout_eval(As *a,int id,unsigned depth) {
  if (depth>128) die(a,1,"assembler layout expression evaluation too deep");
  LayoutExpr node=a->layout_exprs[id];
  if (!node.op) {
    Expr e=node.leaf;
    if(e.neg>=0) die(a,1,"unsupported assembler layout leaf");
    if(e.pos<0) return (LayoutValue){-2,e.k};
    resolve_alias(a,e.pos,0);
    Symbol *s=a->sym+e.pos;
    if(!s->defined||s->s.section==-1)
      die(a,1,"undefined symbol in assembler layout expression");
    return (LayoutValue){s->s.section,e.k+s->s.value};
  }
  LayoutValue x=layout_eval(a,node.left,depth+1),y=layout_eval(a,node.right,depth+1);
  if(node.op=='+') {
    if(x.section!=-2&&y.section!=-2) die(a,1,"non-absolute assembler layout sum");
    return (LayoutValue){x.section==-2?y.section:x.section,x.value+y.value};
  }
  if(node.op=='-') {
    if(y.section==-2) return (LayoutValue){x.section,x.value-y.value};
    if(x.section==y.section) return (LayoutValue){-2,x.value-y.value};
    die(a,1,"cross-section assembler layout difference");
  }
  if(x.section!=-2||y.section!=-2) die(a,1,"non-absolute assembler layout operation");
  uint64_t v=0;
  switch(node.op) {
    case '*': v=x.value*y.value; break;
    case '/': case '%':
      if(!y.value) die(a,-1,"division by zero in assembler layout");
      /* Signed GAS division with the overflow case checked explicitly. */
      if(x.value==UINT64_C(0x8000000000000000)&&y.value==UINT64_MAX)
        die(a,1,"signed division overflow in assembler layout");
      v=node.op=='/'?(uint64_t)((int64_t)x.value/(int64_t)y.value):
                     (uint64_t)((int64_t)x.value%(int64_t)y.value);
      break;
    case '>': v=-(uint64_t)((int64_t)x.value>(int64_t)y.value); break;
    case '<': v=-(uint64_t)((int64_t)x.value<(int64_t)y.value); break;
    case 256+'>': v=-(uint64_t)((int64_t)x.value>=(int64_t)y.value); break;
    case 256+'<': v=-(uint64_t)((int64_t)x.value<=(int64_t)y.value); break;
    case 256+'=': v=-(uint64_t)(x.value==y.value); break;
    case 256+'!': v=-(uint64_t)(x.value!=y.value); break;
    default: die(a,1,"unsupported assembler layout operator");
  }
  return (LayoutValue){-2,v};
}
static int layout_check(As *a) {
  LayoutPlan *plan=a->layout;
  if (plan->pass && plan->n!=a->nlayout_sites)
    die(a,1,"assembler layout directive count changed during replay");
  int changed=0;
  plan->n=a->nlayout_sites;
  for(size_t i=0;i<plan->n;++i) {
    a->line=a->layout_sites[i].line;
    LayoutValue v=layout_eval(a,a->layout_sites[i].root,0);
    if(v.section!=-2||v.value>(UINT64_C(1)<<29))
      die(a,1,"invalid assembler layout count");
    if(v.value!=plan->counts[i]) { plan->counts[i]=v.value;changed=1; }
  }
  return changed;
}
