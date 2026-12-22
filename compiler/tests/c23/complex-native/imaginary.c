/* The imaginary flag may go before or after a floating type suffix. */
static _Complex float single = 0x1.8p+2if;
static _Complex double plain = 3.25J;
static _Complex long double wide = 0x1.0000000000000002p0LI;
static _Complex _Float32 f32 = 0x1.800002p0jF32;
static _Complex _Float64 f64 = 0x1.0000000000001p0f64I;
static _Complex _Float32x f32x = 0x1.0000000000001p0F32xj;
static _Complex _Float64x f64x = 0x1.0000000000000002p0JF64x;

#define CHECK(v,n) (__real__(v)==0 && __imag__(v)==(n))
int main(void){
  _Complex float local = 1'2.fI;
  return !(CHECK(single,6.f) && CHECK(plain,3.25) &&
           CHECK(wide,0x1.0000000000000002p0L) && CHECK(local,12.f) &&
           CHECK(f32,0x1.800002p0f32) && CHECK(f64,0x1.0000000000001p0f64) &&
           CHECK(f32x,0x1.0000000000001p0f32x) &&
           CHECK(f64x,0x1.0000000000000002p0f64x));
}
