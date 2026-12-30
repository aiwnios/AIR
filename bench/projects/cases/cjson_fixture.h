#ifndef AIR_BENCH_CJSON_FIXTURE_H
#define AIR_BENCH_CJSON_FIXTURE_H

/* Keep the original JSON bytes, without running a libc formatter 32,000
 * times during process setup (which external perf-stat/sampling includes). */
static char *json_decimal(char *p, unsigned value) {
 char digits[10]; unsigned n=0;
 do { digits[n++]=(char)('0'+value%10); value/=10; } while(value);
 while(n) *p++=digits[--n];
 return p;
}
static char *json_fixture(void) {
 /* A row has fewer than 80 bytes even at the largest ID. */
 size_t cap=4u<<20; char *s=malloc(cap); CHECK(s);
 char *p=s; *p++='[';
 static const char id[]="{\"id\":", name[]=",\"name\":\"sample-",
   values[]="\",\"v\":[1,", tail[]=",3],\"ok\":true}";
 for(unsigned i=0;i<32000u;++i){
  if(i) *p++=',';
  memcpy(p,id,sizeof(id)-1);p+=sizeof(id)-1;p=json_decimal(p,i);
  memcpy(p,name,sizeof(name)-1);p+=sizeof(name)-1;p=json_decimal(p,i%19);
  memcpy(p,values,sizeof(values)-1);p+=sizeof(values)-1;p=json_decimal(p,i%31);
  memcpy(p,tail,sizeof(tail)-1);p+=sizeof(tail)-1;
 }
 *p++=']';*p='\0';CHECK((size_t)(p-s)<cap);
 return s;
}

#endif
