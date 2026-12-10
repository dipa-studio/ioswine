#pragma once
#include "hardware_buffer.h"
#include "native_window.h"
#include "rect.h"
typedef struct ASurfaceControl ASurfaceControl;
typedef struct ASurfaceTransaction ASurfaceTransaction;
typedef struct ASurfaceTransactionStats ASurfaceTransactionStats;
typedef void (*ASurfaceTransaction_OnComplete)(void *, ASurfaceTransactionStats *);
typedef void (*ASurfaceTransaction_OnCommit)(void *, ASurfaceTransactionStats *);
ASurfaceControl *ASurfaceControl_createFromWindow(ANativeWindow *, const char *);
void ASurfaceControl_release(ASurfaceControl *);
ASurfaceTransaction *ASurfaceTransaction_create(void);
void ASurfaceTransaction_delete(ASurfaceTransaction *);
void ASurfaceTransaction_apply(ASurfaceTransaction *);
void ASurfaceTransaction_setGeometry(ASurfaceTransaction *, ASurfaceControl *, const ARect *, const ARect *, int32_t);
void ASurfaceTransaction_setZOrder(ASurfaceTransaction *, ASurfaceControl *, int32_t);
void ASurfaceTransaction_setBuffer(ASurfaceTransaction *, ASurfaceControl *, AHardwareBuffer *, int);
void ASurfaceTransaction_reparent(ASurfaceTransaction *, ASurfaceControl *, ASurfaceControl *);
void ASurfaceTransaction_setOnComplete(ASurfaceTransaction *, void *, ASurfaceTransaction_OnComplete);
void ASurfaceTransactionStats_getASurfaceControls(ASurfaceTransactionStats *, ASurfaceControl ***, size_t *);
void ASurfaceTransactionStats_releaseASurfaceControls(ASurfaceControl **);
int64_t ASurfaceTransactionStats_getLatchTime(ASurfaceTransactionStats *);
int ASurfaceTransactionStats_getPreviousReleaseFenceFd(ASurfaceTransactionStats *, ASurfaceControl *);
int ASurfaceTransactionStats_getPresentFenceFd(ASurfaceTransactionStats *);
