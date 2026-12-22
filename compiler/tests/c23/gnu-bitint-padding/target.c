void clear15(_BitInt(15) *p, unsigned *calls){ __builtin_clear_padding((++*calls,p)); }
void clear42(volatile _BitInt(42) *p) { __builtin_clear_padding(p); }
void clear115(_BitInt(115) *p) { __builtin_clear_padding(p); }
void clear128(unsigned _BitInt(128) *p,unsigned *calls){__builtin_clear_padding((++*calls,p));}
extern _BitInt(115) reference(_BitInt(115),_BitInt(115));
_BitInt(115) air_wide(_BitInt(115) a,_BitInt(115) b){return a-b;}
_BitInt(115) bridge(_BitInt(115) a,_BitInt(115) b){return reference(a,b);}
