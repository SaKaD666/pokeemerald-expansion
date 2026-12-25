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
    struct tm tmBuf;
    struct tm *tm = localtime_r(&now, &tmBuf);
    if (tm == NULL)
        return;

    s32 year = (tm->tm_year >= 100) ? ((tm->tm_year - 100) % 100) : 0;
    u8 month = (u8)(tm->tm_mon + 1);
    u8 day = (u8)tm->tm_mday;

    sRtc.year = Bcd((u32)year);
    sRtc.month = Bcd(month);
    sRtc.day = Bcd(day);
    sRtc.dayOfWeek = Bcd(tm->tm_wday);
    sRtc.hour = Bcd(tm->tm_hour);
    sRtc.minute = Bcd(tm->tm_min);
    sRtc.second = Bcd(tm->tm_sec);
    sRtc.status = SIIRTCINFO_24HOUR;

    gLocalTime.seconds = tm->tm_sec;
    gLocalTime.minutes = tm->tm_min;
    gLocalTime.hours = tm->tm_hour;
    gLocalTime.days = ConvertDateToDayCount((u8)year, month, day);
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

    result->seconds = t2->seconds - t1->seconds;
    result->minutes = t2->minutes - t1->minutes;
    result->hours = t2->hours - t1->hours;
    result->days = t2->days - t1->days;

    if (result->seconds < 0)
    {
        result->seconds += SECONDS_PER_MINUTE;
        --result->minutes;
    }

    if (result->minutes < 0)
    {
        result->minutes += MINUTES_PER_HOUR;
        --result->hours;
    }

    if (result->hours < 0)
    {
        result->hours += HOURS_PER_DAY;
        --result->days;
    }
}

bool8 IsLeapYear(u32 year)
{
    return (year % 4 == 0) && ((year % 100 != 0) || (year % 400 == 0));
}

u16 ConvertDateToDayCount(u8 year, u8 month, u8 day)
{
    s32 i;
    u16 dayCount = 0;

    for (i = year - 1; i >= 0; i--)
    {
        dayCount += 365;

        if (IsLeapYear((u32)i) == TRUE)
            dayCount++;
    }

    for (i = 0; i < month - 1; i++)
        dayCount += sNumDaysInMonths[i];

    if (month > MONTH_FEB && IsLeapYear(year) == TRUE)
        dayCount++;

    dayCount += day;

    return dayCount;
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
    UpdateRtc();

    s32 hours = gLocalTime.hours;
    if (IsBetweenHours(hours, MORNING_HOUR_BEGIN, MORNING_HOUR_END))
        return TIME_MORNING;
    if (IsBetweenHours(hours, DAY_HOUR_BEGIN, DAY_HOUR_END))
        return TIME_DAY;
    if (IsBetweenHours(hours, EVENING_HOUR_BEGIN, EVENING_HOUR_END))
        return TIME_EVENING;
    if (IsBetweenHours(hours, NIGHT_HOUR_BEGIN, NIGHT_HOUR_END))
        return TIME_NIGHT;

    return TIME_DAY;
}

enum TimeOfDay GetTimeOfDayForDex(void)
{
    enum TimeOfDay timeOfDay = OW_TIME_OF_DAY_ENCOUNTERS ? GetTimeOfDay() : TIME_OF_DAY_DEFAULT;
    if (timeOfDay < TIME_LAST)
    {
        switch (OW_TIMES_OF_DAY)
        {
        case GEN_3:
            if (timeOfDay == TIME_MORNING || timeOfDay == TIME_EVENING)
                timeOfDay++;
            break;
        case GEN_2:
        case GEN_4:
            if (timeOfDay == TIME_EVENING)
                timeOfDay++;
            break;
        }
    }
    return timeOfDay;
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
