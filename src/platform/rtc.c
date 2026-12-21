#ifdef PORTABLE
#include "global.h"
#include "rtc.h"
#include "siirtc.h"
#include <time.h>

struct Time gLocalTime;
const s32 sNumDaysInMonths[MONTH_COUNT] = {31,28,31,30,31,30,31,31,30,31,30,31};

static struct SiiRtcInfo sRtc;

static u8 Bcd(u32 n)
{
    return (u8)(((n / 10) << 4) | (n % 10));
}

static u32 Unbcd(u8 n)
{
    return (n >> 4) * 10 + (n & 0x0F);
}

static void UpdateRtc(void)
{
    time_t now = time(NULL);
    struct tm *tm = localtime(&now);
    if (tm == NULL)
        return;

    sRtc.year = Bcd(tm->tm_year - 100);
    sRtc.month = Bcd(tm->tm_mon + 1);
    sRtc.day = Bcd(tm->tm_mday);
    sRtc.dayOfWeek = Bcd(tm->tm_wday);
    sRtc.hour = Bcd(tm->tm_hour);
    sRtc.minute = Bcd(tm->tm_min);
    sRtc.second = Bcd(tm->tm_sec);
    sRtc.status = SIIRTCINFO_24HOUR;

    gLocalTime.seconds = tm->tm_sec;
    gLocalTime.minutes = tm->tm_min;
    gLocalTime.hours = tm->tm_hour;
    gLocalTime.days = tm->tm_yday;
    
}

void RtcInit(void)
{
    UpdateRtc();
}

void RtcReset(void)
{
    UpdateRtc();
}

u16 RtcGetErrorStatus(void)
{
    return 0;
}

void RtcGetInfo(struct SiiRtcInfo *rtc)
{
    if (rtc != NULL)
    {
        UpdateRtc();
        *rtc = sRtc;
    }
}

void RtcGetDateTime(struct SiiRtcInfo *rtc)
{
    RtcGetInfo(rtc);
}

void RtcGetStatus(struct SiiRtcInfo *rtc)
{
    if (rtc != NULL)
    {
        UpdateRtc();
        rtc->status = sRtc.status;
    }
}

void RtcGetRawInfo(struct SiiRtcInfo *rtc)
{
    RtcGetInfo(rtc);
}

u16 RtcCheckInfo(struct SiiRtcInfo *rtc)
{
    (void)rtc;
    return 0;
}

void RtcCalcLocalTime(void)
{
    UpdateRtc();
}

void RtcInitLocalTimeOffset(s32 hour, s32 minute)
{
    (void)hour;
    (void)minute;
}

void RtcCalcLocalTimeOffset(s32 days, s32 hours, s32 minutes, s32 seconds)
{
    (void)days;
    (void)hours;
    (void)minutes;
    (void)seconds;
}

void CalcTimeDifference(struct Time *result, struct Time *t1, struct Time *t2)
{
    if (result == NULL)
        return;
    if (t1 == NULL || t2 == NULL)
    {
        *result = (struct Time){0};
        return;
    }
    result->seconds = t1->seconds > t2->seconds ? t1->seconds - t2->seconds : t2->seconds - t1->seconds;
    result->minutes = t1->minutes > t2->minutes ? t1->minutes - t2->minutes : t2->minutes - t1->minutes;
    result->hours = t1->hours > t2->hours ? t1->hours - t2->hours : t2->hours - t1->hours;
}

bool8 IsLeapYear(u32 year)
{
    return (year % 4 == 0) && ((year % 100 != 0) || (year % 400 == 0));
}

bool8 IsBetweenHours(s32 hours, s32 begin, s32 end)
{
    if (end < begin)
        return hours >= begin || hours < end;
    else
        return hours >= begin && hours < end;
}

enum TimeOfDay GetTimeOfDay(void)
{
    return TIME_DAY;
}

enum TimeOfDay GetTimeOfDayForDex(void)
{
    return TIME_DAY;
}

u32 RtcGetLocalDayCount(void)
{
    UpdateRtc();
    return (u32)(gLocalTime.days);
}

u16 RtcGetDayCount(struct SiiRtcInfo *rtc)
{
    (void)rtc;
    return (u16)(gLocalTime.days);
}

u32 ConvertBcdToBinary(u8 bcd)
{
    return (u16)Unbcd(bcd);
}

u32 RtcGetMinuteCount(void)
{
    UpdateRtc();
    return gLocalTime.days * 1440 + gLocalTime.hours * 60 + gLocalTime.minutes;
}

#endif
