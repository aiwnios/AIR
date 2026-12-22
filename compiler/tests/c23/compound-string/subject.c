static char *global = (char[]){"abc"};

int main(void)
{
    char *p=(char[]){"abc"};
    char *q=(char[6]){"abc"};
    char (*r)[3]=&(char[3]){"abc"};
    char matrix[2][4]={"abc", "def"};
    unsigned short (*wide)[5]=&(unsigned short[5]){u"hi"};

    if (p[0]!='a' || p[1]!='b' || p[2]!='c' || p[3]) return 1;
    if (q[0]!='a' || q[3] || q[4] || q[5]) return 2;
    if ((*r)[0]!='a' || (*r)[1]!='b' || (*r)[2]!='c') return 3;
    if ((*wide)[0]!='h' || (*wide)[1]!='i' || (*wide)[2] || (*wide)[4]) return 4;
    p[0]='x'; q[1]='y'; (*r)[2]='z';
    if (global[0]!='a' || global[1]!='b' || global[2]!='c' || global[3]) return 5;
    if (p[0]!='x' || p[1]!='b' || q[0]!='a' || q[1]!='y' || (*r)[2]!='z') return 6;
    if (matrix[0][0]!='a' || matrix[1][0]!='d' || matrix[1][3]) return 7;
    return 0;
}
