#include "fixture.h"
int main(void) {
    struct packet p=produce(U,S0,H,N);
    return p.u!=255||p.s!=-128||p.h!=256||p.n!=-129;
}
