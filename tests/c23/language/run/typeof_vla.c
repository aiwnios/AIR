static int n = 3;
int main(void) {
    typeof(int [++n]) a = {};
    return n != 4 || sizeof a != 4 * sizeof(int) || a[3] != 0;
}
