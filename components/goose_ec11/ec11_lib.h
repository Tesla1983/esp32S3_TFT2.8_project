#pragma once
#include <stdint.h>
#if (defined(__GNUC__) || defined(__clang__)) && !defined(__TINYC__)
#define GS_ALIGN1 __attribute__((aligned(1)))
#else
#define GS_ALIGN1
#endif
typedef int16_t gs_i16 GS_ALIGN1;
typedef int32_t gs_i32 GS_ALIGN1;
typedef int64_t gs_i64 GS_ALIGN1;
typedef uint16_t gs_u16 GS_ALIGN1;
typedef uint32_t gs_u32 GS_ALIGN1;
typedef uint64_t gs_u64 GS_ALIGN1;
typedef float gs_f32 GS_ALIGN1;
typedef double gs_f64 GS_ALIGN1;
typedef struct gs_stack gs_stack;
#pragma pack(push, 1)
typedef struct { uint8_t *base; int64_t len; } gs_rhdr;
typedef struct { gs_rhdr *hdr; gs_stack *stk; } gs_rref;
typedef struct { gs_rhdr *hdr; gs_stack *stk; gs_rhdr *fl; gs_stack *flstk; } gs_pref;

typedef struct W_g W_g;
struct W_g {
    int32_t n_g;
};

typedef struct { uint8_t *data; int64_t len; } sl_u8;

#pragma pack(pop)

#ifdef __cplusplus
extern "C" {
#endif
void ec11_init(int argc, char **argv);
void ec11_exit(void);
void ec11_reset(gs_i32 gs_export_arg0, gs_i32 gs_export_arg1);
gs_i64 ec11_step(gs_i32 gs_export_arg0_2, gs_i32 gs_export_arg1_2);
gs_i64 ec11_position(void);
gs_i64 ec11_detents(void);
gs_i64 ec11_thread_probe(void);
/* ESP32 port: attach/detach a thread this program did not create. */
int ec11_thread_attach(int64_t regions);
void ec11_thread_detach(void);
#ifdef __cplusplus
}
#endif
