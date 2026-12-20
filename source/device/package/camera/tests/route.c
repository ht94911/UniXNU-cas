#include <assert.h>
#include "NezhaCameraRoute.h"
int main(void)
{
    struct NzRouteState s={.available=4,.lens=NzWide,.active=1,.issued=1};
    struct NzRouteCommand q={.version=1};
    assert(sizeof q==24 && nz_route_command(&s,&q) && q.available==4);
    q=(struct NzRouteCommand){1,NzRouteSelect,NzUltra,0,2};
    assert(!nz_route_command(&s,&q));
    s.available=0x1e;
    assert(nz_route_command(&s,&q) && s.requested==2 && s.lens==NzWide);
    assert(!nz_route_complete(&s,NzTele,2) && !nz_route_complete(&s,NzUltra,1));
    q=(struct NzRouteCommand){1,NzRouteSelect,NzWide,0,1};
    assert(nz_route_command(&s,&q) && !s.requested && !nz_route_complete(&s,NzUltra,2));
    q=(struct NzRouteCommand){1,NzRouteSelect,NzTele,0,3};
    assert(nz_route_command(&s,&q) && nz_route_complete(&s,NzTele,3) && s.lens==NzTele);
    q=(struct NzRouteCommand){1,NzRouteSelect,NzFront,0,4};
    assert(!nz_route_command(&s,&q));
}
