#ifdef PORTABLE
#include "global.h"
#include "platform/dma.h"
#include <stdio.h>
#include <string.h>

static u32 DecodeDmaCount(int dmaNum, u32 control)
{
    u32 count = control & 0xFFFFu;
    if (count == 0)
        return (dmaNum == 3) ? 0x10000u : 0x4000u;
    return count;
}

static struct DMATransfer {
    union {
        const void *src;
        const u16 *src16;
        const u32 *src32;
    };
    union {
        void *dst;
        vu16 *dst16;
        vu32 *dst32;
    };
    u32 size;
    u16 control;
} DMAList[DMA_COUNT];

static struct DMATransfer DMASet[DMA_COUNT];

bool Dma_HasActiveHBlank(void)
{
    for (int dmaNum = 0; dmaNum < DMA_COUNT; dmaNum++)
    {
        u32 dmaCntReg = (&REG_DMA0CNT)[dmaNum * 3];
        if ((((dmaCntReg >> 16) & DMA_ENABLE) != 0)
            && ((DMAList[dmaNum].control & DMA_ENABLE) != 0)
            && (((DMAList[dmaNum].control & DMA_START_MASK) >> 12) == DMA_HBLANK))
            return true;
    }
    return false;
}

void RunDMAs(u32 type)
{
    for (int dmaNum = 0; dmaNum < DMA_COUNT; dmaNum++)
    {
        struct DMATransfer *dma = &DMAList[dmaNum];
        u32 dmaCntReg = (&REG_DMA0CNT)[dmaNum * 3];
        if (!((dmaCntReg >> 16) & DMA_ENABLE))
        {
            dma->control &= ~DMA_ENABLE;
        }
        
        if ( (dma->control & DMA_ENABLE) &&
           (((dma->control & DMA_START_MASK) >> 12) == type))
        {
            //printf("DMA%d src=%p, dest=%p, control=%d\n", dmaNum, dma->src, dma->dst, dma->control);
            if (dma->src == NULL || dma->dst == NULL)
            {
                if (!(dma->control & DMA_REPEAT))
                    dma->control &= ~DMA_ENABLE;
                continue;
            }
            for (u32 i = 0; i < dma->size; i++)
            {
                if (dma->control & DMA_32BIT)
                {
                    u32 val;
                    memcpy(&val, dma->src, sizeof(val));
                    memcpy(dma->dst, &val, sizeof(val));
                }
                else
                {
                    u16 val;
                    memcpy(&val, dma->src, sizeof(val));
                    memcpy(dma->dst, &val, sizeof(val));
                }

                // process destination pointer changes
                if (((dma->control) & DMA_DEST_MASK) == DMA_DEST_INC)
                {
                    if ((dma->control) & DMA_32BIT)
                            dma->dst32++;
                    else    dma->dst16++;
                }
                else if (((dma->control) & DMA_DEST_MASK) == DMA_DEST_DEC)
                {
                    if ((dma->control) & DMA_32BIT)
                            dma->dst32--;
                    else    dma->dst16--;
                }
                else if (((dma->control) & DMA_DEST_MASK) == DMA_DEST_RELOAD)
                {
                    if ((dma->control) & DMA_32BIT)
                            dma->dst32++;
                    else    dma->dst16++;
                }

                // process source pointer changes
                if (((dma->control) & DMA_SRC_MASK) == DMA_SRC_INC)
                {
                    if ((dma->control) & DMA_32BIT)
                            dma->src32++;
                    else    dma->src16++;
                }
                else if (((dma->control) & DMA_SRC_MASK) == DMA_SRC_DEC)
                {
                    if ((dma->control) & DMA_32BIT)
                            dma->src32--;
                    else    dma->src16--;
                }
            }

            if (dma->control & DMA_REPEAT)
            {
                dma->size = DecodeDmaCount(dmaNum, (&REG_DMA0CNT)[dmaNum * 3]);
                if (((dma->control) & DMA_DEST_MASK) == DMA_DEST_RELOAD)
                {
                    dma->dst = DMASet[dmaNum].dst;
                }
            }
            else
            {
                dma->control &= ~DMA_ENABLE;
            }
        }
    }
}

void DmaSet(int dmaNum, const volatile void *src, volatile void *dest, u32 control)
{
    const void *srcPtr = (const void *)src;
    void *destPtr = (void *)dest;

    if (dmaNum < 0 || dmaNum >= DMA_COUNT)
    {
        fprintf(stderr, "DmaSet with invalid DMA number: dmaNum=%d, src=%p, dest=%p, control=%d\n", dmaNum, srcPtr, destPtr, control);
        return;
    }

    struct DMATransfer *dma = &DMASet[dmaNum];
    dma->src = srcPtr;
    dma->dst = destPtr;
    dma->size = DecodeDmaCount(dmaNum, control);
    dma->control = control >> 16;
    
    //todo: get rid of these
    (&REG_DMA0SAD)[dmaNum * 3] = (u32)(uintptr_t)srcPtr;
    (&REG_DMA0DAD)[dmaNum * 3] = (u32)(uintptr_t)destPtr;
    (&REG_DMA0CNT)[dmaNum * 3] = control;

    dma = &DMAList[dmaNum];
    dma->src = srcPtr;
    dma->dst = destPtr;
    dma->size = DecodeDmaCount(dmaNum, control);
    dma->control = control >> 16;

    RunDMAs(DMA_NOW);
}
#endif //PORTABLE