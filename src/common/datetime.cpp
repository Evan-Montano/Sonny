// datetime.cpp
// Implementation of the DateTime class.

#include "datetime.hpp"
#include <chrono>
#include <format>
#include <stdexcept>

namespace Common {

    namespace {
        using namespace std::chrono;

        // Supported calendar range as a half-open interval [FIRST_DAY, END_DAY): years 1..32767.
        // The upper bound keeps every valid year representable by DateTime's uint16_t Year field.
        constexpr auto FIRST_DAY = sys_days{year{1}/January/1};
        constexpr auto END_DAY = sys_days{year{32767}/December/31} + days{1};
        constexpr auto FIRST_TIMESTAMP_SECONDS = duration_cast<seconds>(FIRST_DAY.time_since_epoch()).count();
        constexpr auto END_TIMESTAMP_SECONDS = duration_cast<seconds>(END_DAY.time_since_epoch()).count();

        const std::chrono::time_zone* ResolveZone(const TimeZone zone) {
            switch (zone) {
                case TimeZone::NewYork: return std::chrono::locate_zone("America/New_York");
                case TimeZone::UTC: return std::chrono::locate_zone("UTC");
                default: return std::chrono::current_zone();
            }
        }

        // Maps the legacy bool "newYorkTime" parameters onto a TimeZone.
        TimeZone ZoneFor(const bool newYorkTime) {
            return newYorkTime ? TimeZone::NewYork : TimeZone::Local;
        }

        // Calendar date without validation; callers check ok() or range where needed.
        sys_days ToDays(const std::uint16_t yearValue, const std::uint8_t monthValue, const std::uint8_t dayValue) {
            return sys_days{year{yearValue}/month{monthValue}/day{dayValue}};
        }
    }


    DateTime::DateTime(const UnixTimestamp &ts,
                       const bool &newYorkTime)
        : DateTime(ts, ZoneFor(newYorkTime)) {
    }

    DateTime::DateTime(const UnixTimestamp ts, const TimeZone zone)
        : Timestamp(ts), Zone(zone) {
        CalculateCalendarFromTimestamp();
    }

    DateTime::DateTime(
            const std::uint16_t &year,
            const std::uint8_t &month,
            const std::uint8_t &day,
            const std::uint8_t &hour,
            const std::uint8_t &minute,
            const std::uint8_t &second,
            const bool &newYorkTime
        )
        : DateTime(year, month, day, hour, minute, second, ZoneFor(newYorkTime)) {
    }

    DateTime::DateTime(const std::uint16_t year, const std::uint8_t month, const std::uint8_t day,
                       const std::uint8_t hour, const std::uint8_t minute, const std::uint8_t second,
                       const TimeZone zone)
        : Year(year), Month(month), Day(day), Hour(hour), Minute(minute), Second(second), Zone(zone) {
        CalculateTimestampFromCalendar();
    }


    void DateTime::CalculateCalendarFromTimestamp() {
        using namespace std::chrono;

        // Check before any calendar conversion or zone-offset arithmetic can overflow/wrap.
        if (Timestamp < FIRST_TIMESTAMP_SECONDS || Timestamp >= END_TIMESTAMP_SECONDS) {
            throw std::out_of_range("DateTime must be within calendar years 1..32767 in UTC.");
        }
        const sys_seconds tp{seconds{this->Timestamp}};

        const auto *zone = ResolveZone(Zone);

        const zoned_time localTime{zone, tp};
        const auto localTp = localTime.get_local_time();

        // The zone offset can push an in-range UTC instant just outside the range locally.
        const local_days dayPoint = floor<days>(localTp);
        if (dayPoint.time_since_epoch() < FIRST_DAY.time_since_epoch() ||
            dayPoint.time_since_epoch() >= END_DAY.time_since_epoch()) {
            throw std::out_of_range("DateTime must be within calendar years 1..32767 in its display zone.");
        }
        const year_month_day ymd{dayPoint};
        const hh_mm_ss timeOfDay{localTp - dayPoint};

        this->Year = static_cast<std::uint16_t>(int(ymd.year()));
        this->Month = static_cast<std::uint8_t>(unsigned(ymd.month()));
        this->Day = static_cast<std::uint8_t>(unsigned(ymd.day()));
        this->Hour = static_cast<std::uint8_t>(timeOfDay.hours().count());
        this->Minute = static_cast<std::uint8_t>(timeOfDay.minutes().count());
        this->Second = static_cast<std::uint8_t>(timeOfDay.seconds().count());
    }

    void DateTime::CalculateTimestampFromCalendar() {
        using namespace std::chrono;

        const auto *zone = ResolveZone(Zone);

        if (Year < 1 || Year > 32767) {
            throw std::out_of_range("DateTime calendar year must be within 1..32767.");
        }
        const year_month_day date{year{Year}, month{Month}, day{Day}};
        if (!date.ok() || Hour > 23 || Minute > 59 || Second > 59) {
            throw std::invalid_argument("Invalid DateTime calendar date or time.");
        }
        const local_days dayPoint{date};

        const local_seconds localTp =
            dayPoint +
            hours{this->Hour} +
            minutes{this->Minute} +
            seconds{this->Second};

        // Throws nonexistent_local_time/ambiguous_local_time for DST gaps and overlaps.
        const zoned_time localTime{zone, localTp};

        const sys_seconds sysTp = localTime.get_sys_time();

        this->Timestamp = sysTp.time_since_epoch().count();
        // Re-derive the fields from the instant so the range check also applies in the display zone.
        CalculateCalendarFromTimestamp();
    }

    const UnixTimestamp &DateTime::GetTimestamp() const {
        return this->Timestamp;
    }

    void DateTime::SetTimestamp(const UnixTimestamp &ts) {
        // Build a complete replacement first so a range error leaves *this unchanged.
        *this = DateTime(ts, Zone);
    }


    DateTime DateTime::FromTimestampMilliseconds(const std::int64_t timestampMs, const TimeZone zone) {
        // C++ integer division truncates toward zero; calendar conversion needs floor instead.
        UnixTimestamp seconds = timestampMs / 1000;
        std::int64_t remainderMs = timestampMs % 1000;
        if (remainderMs < 0) {
            --seconds;
            remainderMs += 1000;
        }
        DateTime result(seconds, zone);
        result.Millisecond = static_cast<std::uint16_t>(remainderMs);
        return result;
    }

    std::int64_t DateTime::GetTimestampMilliseconds() const {
        // The validated calendar range fits comfortably in signed 64-bit milliseconds.
        return Timestamp * 1000 + Millisecond;
    }

    std::int64_t DateTime::GetCurrentTimestampMilliseconds() {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()
        ).count();
    }

    const std::uint16_t &DateTime::GetYear() const {
        return this->Year;
    }

    void DateTime::SetYear(const std::uint16_t &year) {
        SetCalendar(year, Month, Day, Hour, Minute, Second);
    }


    const std::uint8_t &DateTime::GetMonth() const {
        return this->Month;
    }

    void DateTime::SetMonth(const std::uint8_t &month) {
        SetCalendar(Year, month, Day, Hour, Minute, Second);
    }


    const std::uint8_t &DateTime::GetDay() const {
        return this->Day;
    }

    void DateTime::SetDay(const std::uint8_t &day) {
        SetCalendar(Year, Month, day, Hour, Minute, Second);
    }


    const std::uint8_t &DateTime::GetHour() const {
        return this->Hour;
    }

    void DateTime::SetHour(const std::uint8_t &hour) {
        SetCalendar(Year, Month, Day, hour, Minute, Second);
    }


    const std::uint8_t &DateTime::GetMinute() const {
        return this->Minute;
    }

    void DateTime::SetMinute(const std::uint8_t &minute) {
        SetCalendar(Year, Month, Day, Hour, minute, Second);
    }


    const std::uint8_t &DateTime::GetSecond() const {
        return this->Second;
    }

    void DateTime::SetSecond(const std::uint8_t &second) {
        SetCalendar(Year, Month, Day, Hour, Minute, second);
    }

    void DateTime::SetCalendar(const std::uint16_t year, const std::uint8_t month, const std::uint8_t day,
                               const std::uint8_t hour, const std::uint8_t minute, const std::uint8_t second) {
        // Build a complete replacement first so a validation error leaves *this unchanged.
        DateTime replacement(year, month, day, hour, minute, second, Zone);
        replacement.Millisecond = Millisecond;
        *this = replacement;
    }

    std::string DateTime::ToString_TS() const {
        return std::to_string(this->Timestamp);
    }

    std::string DateTime::ToString_DT() const {
        return std::format(
            "{:04}-{:02}-{:02} {:02}:{:02}:{:02}",
            this->Year,
            static_cast<int>(this->Month),
            static_cast<int>(this->Day),
            static_cast<int>(this->Hour),
            static_cast<int>(this->Minute),
            static_cast<int>(this->Second)
        );
    }

    std::string DateTime::ToString_Date() const {
        return std::format(
            "{:04}-{:02}-{:02}",
            this->Year,
            static_cast<int>(this->Month),
            static_cast<int>(this->Day)
        );
    }

    std::string DateTime::ToString_Time() const {
        return std::format(
            "{:02}:{:02}:{:02}",
            static_cast<int>(this->Hour),
            static_cast<int>(this->Minute),
            static_cast<int>(this->Second)
        );
    }

    std::string DateTime::ToString_UTC() const {
        return std::format("{:%Y-%m-%dT%H:%M:%SZ}", std::chrono::sys_seconds{std::chrono::seconds{Timestamp}});
    }

    bool DateTime::IsWeekday() const {
        const std::chrono::weekday weekday{ToDays(Year, Month, Day)};
        return weekday != std::chrono::Saturday && weekday != std::chrono::Sunday;
    }

    DateTime DateTime::GetCurrentDateTime(const bool& newYorkTime) {
        return GetCurrentDateTime(ZoneFor(newYorkTime));
    }

    DateTime DateTime::GetCurrentDateTime(const TimeZone zone) {
        return FromTimestampMilliseconds(GetCurrentTimestampMilliseconds(), zone);
    }

    DateTime DateTime::GetYesterdayDateTime(const bool &newYorkTime) {
        return GetYesterdayDateTime(ZoneFor(newYorkTime));
    }

    DateTime DateTime::GetYesterdayDateTime(const TimeZone zone) {
        DateTime yesterday = GetCurrentDateTime(zone);
        yesterday.PreviousDay();
        return yesterday;
    }

    void DateTime::NextDay() {
        StepDays(1);
    }

    void DateTime::PreviousDay() {
        StepDays(-1);
    }

    void DateTime::StepDays(const int dayCount) {
        using namespace std::chrono;
        const sys_days target = ToDays(Year, Month, Day) + days{dayCount};
        if (target < FIRST_DAY || target >= END_DAY) {
            throw std::out_of_range("DateTime calendar day is outside years 1..32767.");
        }
        const year_month_day date{target};
        // Apply the date once, avoiding invalid intermediate month/day combinations.
        SetCalendar(static_cast<std::uint16_t>(int(date.year())),
                    static_cast<std::uint8_t>(unsigned(date.month())),
                    static_cast<std::uint8_t>(unsigned(date.day())), Hour, Minute, Second);
    }

    bool DateTime::Equal(const DateTime &dt, const bool &dayOnly) const {
        if (dayOnly) {
            return dt.Year == Year && dt.Month == Month && dt.Day == Day;
        }
        return dt.Timestamp == Timestamp && dt.Millisecond == Millisecond;
    }

    bool DateTime::operator<(const DateTime &dt) const {
        return Timestamp < dt.Timestamp || (Timestamp == dt.Timestamp && Millisecond < dt.Millisecond);
    }

    bool DateTime::operator>(const DateTime &dt) const {
        return dt < *this;
    }

    bool DateTime::operator<=(const DateTime &dt) const {
        return !(dt < *this);
    }

    bool DateTime::operator>=(const DateTime &dt) const {
        return !(*this < dt);
    }

    long DateTime::operator-(const DateTime &dt) const {
        const auto dayDifference = ToDays(Year, Month, Day) - ToDays(dt.Year, dt.Month, dt.Day);
        return dayDifference.count();
    }

}
