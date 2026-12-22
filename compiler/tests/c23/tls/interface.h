#ifndef AIR_TLS_INTERFACE
#define AIR_TLS_INTERFACE

typedef struct {
    int *provider_addr, *consumer_addr;
    int before, after, local_state, zero_state, consumer_state;
} Snapshot;
extern _Thread_local int fixture_tls;
int *provider_addr(void);
void provider_update(int, Snapshot *);
void consumer_run(int, Snapshot *);
#endif
