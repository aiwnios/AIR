#include "common.h"
#define PCRE2_CODE_UNIT_WIDTH 8
#include <pcre2.h>
static const char *patterns[]={
    "^EVT:([A-Z]+):([0-9]{6})$", "^user=([a-z]+)@([a-z]+)[.]org$", "^([0-9A-F]{8})/([a-z]+)$"
};
static pcre2_code *compile(unsigned p) {
    int err;PCRE2_SIZE off;pcre2_code *c=pcre2_compile((PCRE2_SPTR)patterns[p],PCRE2_ZERO_TERMINATED,0,&err,&off,NULL);
    if(!c){fprintf(stderr,"pattern %u compile error %d at %zu\n",p,err,(size_t)off);exit(2);}return c;
}
int main(int argc,char **argv) {
    unsigned n=count_arg(argc,argv); (void)argv[2];
    uint32_t jit=1;require(pcre2_config(PCRE2_CONFIG_JIT,&jit)>=0 && jit==0,"JIT disabled");
    char (*subjects)[48]=calloc(n,sizeof *subjects);require(subjects!=NULL,"subjects");
    for(unsigned i=0;i<n;i++)switch(i&3){
        case 0:snprintf(subjects[i],48,"EVT:%s:%06u",(i&4)?"OPEN":"CLOSE",i%1000000);break;
        case 1:strcpy(subjects[i],(i&4)?"user=amy@west.org":"user=bob@east.org");break;
        case 2:snprintf(subjects[i],48,"%08X/%s",i*2654435761u,(i&4)?"alpha":"phi");break;
        default:snprintf(subjects[i],48,"discard:%u",i);break;
    }
    unsigned reps=n/64;stamp t=now();
    for(unsigned i=0;i<reps;i++)for(unsigned p=0;p<3;p++){pcre2_code *tmp=compile(p);pcre2_code_free(tmp);}
    measure("compile",t);pcre2_code *code[3];for(unsigned p=0;p<3;p++)code[p]=compile(p);
    pcre2_match_data *data=pcre2_match_data_create(4,NULL);require(data!=NULL,"match data");
    uint64_t h=UINT64_C(14695981039346656037);unsigned matched=0;t=now();
    for(unsigned i=0;i<n;i++) for(unsigned p=0;p<3;p++) {
        size_t len=strlen(subjects[i]);int rc=pcre2_match(code[p],(PCRE2_SPTR)subjects[i],len,0,0,data,NULL);
        if((i&3)!=p){require(rc==PCRE2_ERROR_NOMATCH,"expected no-match");continue;}
        require(rc==3,"expected two captures");PCRE2_SIZE *ov=pcre2_get_ovector_pointer(data);
        require(ov[0]==0 && ov[1]==len && ov[2]<ov[3] && ov[3]<ov[4] && ov[4]<ov[5] && ov[5]<=len,"capture offsets");
        for(unsigned j=0;j<6;j++)h=mix(h,ov[j]);matched++;
    }
    measure("match",t);require(matched==3*n/4,"match count");
    printf("pcre2 n=%u compiled=%u tried=%u matched=%u hash=%016" PRIx64 "\n",n,3*reps,3*n,matched,h);
    pcre2_match_data_free(data);for(unsigned p=0;p<3;p++)pcre2_code_free(code[p]);free(subjects);return 0;
}
