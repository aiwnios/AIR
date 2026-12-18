static_assert(_Countof("word")==5);
static_assert(_Countof(int[3][2])==3);
static_assert(_Generic(_Countof(int[3]), unsigned long:1, default:0));

int main(void){
  int n=4;
  int row[n];
  int matrix[2][n];
  int (*p)[n]=&matrix[0];
  if(_Countof row!=4 || _Countof(matrix)!=2)return 1;
  if(_Countof(int[7][n++])!=7 || n!=4)return 2;
  if(_Countof(int[n++][7])!=4 || n!=5)return 3;
  if(_Countof(*p++)!=4 || p!=&matrix[1])return 4;
  if(_Countof(*(int (*)[2][n++])0)!=2 || n!=5)return 5;
  return 0;
}
