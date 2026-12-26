#include "common.h"
#include <libxml/parser.h>
#include <libxml/tree.h>
#include <libxml/xpath.h>
typedef struct { unsigned starts,ends,rows,values; } sax_count;
static void sax_start(void *raw,const xmlChar *name,const xmlChar **attrs){
    sax_count *c=raw;(void)attrs;c->starts++;
    if(!xmlStrcmp(name,BAD_CAST "r"))c->rows++;
    if(!xmlStrcmp(name,BAD_CAST "v"))c->values++;
}
static void sax_end(void *raw,const xmlChar *name){(void)name;((sax_count*)raw)->ends++;}
static unsigned val(unsigned i){return (i*2654435761u)^0xa5a5a5a5u;}
int main(int argc,char **argv) {
    unsigned n=count_arg(argc,argv); (void)argv[2];
    size_t cap=80u*(size_t)n+32u,len=6;char *src=malloc(cap);require(src!=NULL,"xml buffer");memcpy(src,"<root>",6);
    for(unsigned i=0;i<n;i++){
        int k=snprintf(src+len,cap-len,"<r id='%u' g='%u'><v>%08x</v></r>",i,i&7,val(i));
        require(k>0 && (size_t)k<cap-len,"xml generation");len+=(size_t)k;
    }
    memcpy(src+len,"</root>",8);len+=7;xmlInitParser();stamp t=now();
    xmlDocPtr doc=xmlReadMemory(src,(int)len,NULL,NULL,XML_PARSE_NONET|XML_PARSE_NOBLANKS);
    require(doc!=NULL,"DOM parse");measure("dom_parse",t);t=now();
    xmlXPathContextPtr ctx=xmlXPathNewContext(doc);require(ctx!=NULL,"XPath context");
    xmlXPathObjectPtr obj=xmlXPathEvalExpression(BAD_CAST "/root/r[@g='3']/v",ctx);
    require(obj && obj->type==XPATH_NODESET && obj->nodesetval && (unsigned)obj->nodesetval->nodeNr==n/8,"XPath count");
    uint64_t h=UINT64_C(14695981039346656037);
    for(unsigned j=0;j<n/8;j++) {
        xmlChar *text=xmlNodeGetContent(obj->nodesetval->nodeTab[j]);char expected[9];
        snprintf(expected,sizeof expected,"%08x",val(8*j+3));
        require(text && !xmlStrcmp(text,BAD_CAST expected),"XPath ordered contents");
        for(int k=0;k<8;k++)h=mix(h,text[k]);xmlFree(text);
    }
    xmlXPathFreeObject(obj);xmlXPathFreeContext(ctx);measure("xpath",t);t=now();
    xmlFreeDoc(doc);measure("dom_free",t);
    xmlSAXHandler sax={0};sax.startElement=sax_start;sax.endElement=sax_end;sax_count c={0};
    t=now();int rc=xmlSAXUserParseMemory(&sax,&c,src,(int)len);
    require(rc==0 && c.rows==n && c.values==n && c.starts==2*n+1 && c.ends==c.starts,"SAX element counts");
    measure("sax",t);printf("libxml2 n=%u bytes=%zu xpath=%u events=%u hash=%016" PRIx64 "\n",n,len,n/8,c.starts+c.ends,h);
    free(src);xmlCleanupParser();return 0;
}
