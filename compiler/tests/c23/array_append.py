"""Positional prefix, first overwrite, GNU ranges and brace elision share one cursor."""
import pathlib
import subprocess
import sys
import tempfile

air, host = sys.argv[1:]
values = [str((i * 13 + 19) % 211) for i in range(16000)]
source = r"""
static const unsigned char table[] = { @VALUES@ };
static const int replaced[]={9,8,7,[0]=2,3,[4 ... 6]=7,8};
static const int nested[3][2]={1,2,{3,4},[0][1]=5};
static const char names[][4]={"abc","def",[0][1]='X'};
struct point {int x,y;};
static const struct point points[]={{1,2},{3,4},[0].y=5};
int main(void){
  for(unsigned i=0;i<sizeof(table);++i) if(table[i]!=(i*13+19)%211)return 1;
  int expected[]={2,3,7,0,7,7,7,8};
  for(unsigned i=0;i<8;i++)if(replaced[i]!=expected[i])return 2;
  if(nested[0][0]!=1||nested[0][1]!=5||nested[1][0]!=3||nested[1][1]!=4)return 3;
  if(names[0][0]!='a'||names[0][1]!='X'||names[0][2]!='c'||names[1][2]!='f')return 4;
  if(points[0].x!=1||points[0].y!=5||points[1].x!=3||points[1].y!=4)return 5;
  int n=0,a[6]={1,2,3,[3 ... 5]=++n};return n!=1||a[2]!=3||a[3]!=1||a[5]!=1;
}
""".replace("@VALUES@", ",".join(values))
with tempfile.TemporaryDirectory() as tmp:
    root = pathlib.Path(tmp)
    (root / "test.c").write_text(source)
    for cc in (host, air):
        subprocess.run([cc,"-std=gnu11","-O2","test.c","-o","run"],cwd=root,check=True)
        subprocess.run([root / "run"],cwd=root,check=True)
    (root / "bad.c").write_text("int a[2]={1,2,3};")
    bad=subprocess.run([air,"-std=gnu11","-fsyntax-only","bad.c"],cwd=root,capture_output=True)
    assert bad.returncode and b"excess initializer" in bad.stderr, bad.stderr
