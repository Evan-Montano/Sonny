// datetime.hpp
// Calendar date-time type that converts between Unix timestamps and
// human-readable dates in a selected display time zone.

#pragma once

#include <cstdint>
#include <string>

namespace Common {

    // Month numbers, for readable calendar construction such as DateTime(2026, AUG, 24, ...).
    inline constexpr std::uint8_t JAN = 1;
    inline constexpr std::uint8_t FEB = 2;
    inline constexpr std::uint8_t MAR = 3;
    inline constexpr std::uint8_t APR = 4;
    inline constexpr std::uint8_t MAY = 5;
    inline constexpr std::uint8_t JUN = 6;
    inline constexpr std::uint8_t JUL = 7;
    inline constexpr std::uint8_t AUG = 8;
    inline constexpr std::uint8_t SEP = 9;
    inline constexpr std::uint8_t OCT = 10;
    inline constexpr std::uint8_t NOV = 11;
    inline constexpr std::uint8_t DEC = 12;

    // Seconds since the Unix epoch; signed so dates before 1970 remain representable.
    using UnixTimestamp = std::int64_t;

    /**
     * @brief Display time zone used to derive a DateTime's calendar fields.
     *
     * Local resolves to the machine's current zone each time it is used.
     */
    enum class TimeZone { Local, NewYork, UTC };

    /**
     * @brief Represents a validated calendar date and Unix timestamp in a selected time zone.
     *
     * The timestamp (whole seconds plus a retained millisecond fraction) is the source of
     * truth; the year..second fields are its calendar view in the display zone. Every
     * mutation rebuilds the whole object so both views always agree.
     *
     * Calendar years 1..32767 must be representable in UTC and the display zone.
     * Invalid dates and times are rejected; failed setters preserve the previous value.
     * Wall-clock times that are skipped or repeated by a daylight-saving transition throw
     * std::chrono::nonexistent_local_time or std::chrono::ambiguous_local_time.
     */
    class DateTime {
    public:
        // CONSTRUCTOR

        /**
         * @brief Construct from whole Unix seconds, displayed in New York or local time.
         *
         * @throws std::out_of_range If the instant is outside the supported calendar range.
         */
        explicit DateTime(const UnixTimestamp &ts = 0,
                          const bool &newYorkTime = false);

        /** @brief Construct from whole Unix seconds, displayed in the given zone. */
        explicit DateTime(UnixTimestamp ts, TimeZone zone);

        /**
         * @brief Construct from calendar fields interpreted as New York or local wall-clock time.
         *
         * @throws std::out_of_range If the year is outside 1..32767.
         * @throws std::invalid_argument If the date or time of day is invalid.
         */
        explicit DateTime(
            const std::uint16_t &year = 1970,
            const std::uint8_t &month = 1,
            const std::uint8_t &day = 1,
            const std::uint8_t &hour = 0,
            const std::uint8_t &minute = 0,
            const std::uint8_t &second = 0,
            const bool &newYorkTime = false
        );

        /** @brief Construct from calendar fields interpreted as wall-clock time in the given zone. */
        DateTime(std::uint16_t year, std::uint8_t month, std::uint8_t day,
                 std::uint8_t hour, std::uint8_t minute, std::uint8_t second, TimeZone zone);

        // METHODS

        /** @brief Whole Unix seconds, floored; the millisecond fraction is not included. */
        [[nodiscard]] const UnixTimestamp &GetTimestamp() const;
        /** @brief Replace the instant with whole Unix seconds, clearing the millisecond fraction. */
        void SetTimestamp(const UnixTimestamp &ts);

        /** @brief Construct from signed milliseconds, flooring negative timestamps to seconds. */
        static DateTime FromTimestampMilliseconds(std::int64_t timestampMs, TimeZone zone = TimeZone::Local);
        /** @brief Full Unix timestamp, including the retained fractional second. */
        [[nodiscard]] std::int64_t GetTimestampMilliseconds() const;
        /** @brief Current wall-clock Unix timestamp in milliseconds. */
        static std::int64_t GetCurrentTimestampMilliseconds();

        // Calendar fields are in the display zone. Setters keep the other fields and the
        // millisecond fraction, and throw without modifying the object if the result is invalid.

        [[nodiscard]] const std::uint16_t &GetYear() const;
        void SetYear(const std::uint16_t &year);

        [[nodiscard]] const std::uint8_t &GetMonth() const;
        void SetMonth(const std::uint8_t &month);

        [[nodiscard]] const std::uint8_t &GetDay() const;
        void SetDay(const std::uint8_t &day);

        [[nodiscard]] const std::uint8_t &GetHour() const;
        void SetHour(const std::uint8_t &hour);

        [[nodiscard]] const std::uint8_t &GetMinute() const;
        void SetMinute(const std::uint8_t &minute);

        [[nodiscard]] const std::uint8_t &GetSecond() const;
        void SetSecond(const std::uint8_t &second);

        /** @brief Whole Unix seconds as a decimal string. */
        [[nodiscard]] std::string ToString_TS() const;
        /** @brief Display-zone "YYYY-MM-DD HH:MM:SS". */
        [[nodiscard]] std::string ToString_DT() const;
        /** @brief Display-zone "YYYY-MM-DD". */
        [[nodiscard]] std::string ToString_Date() const;
        /** @brief Display-zone "HH:MM:SS". */
        [[nodiscard]] std::string ToString_Time() const;
        /** @brief Format the instant as UTC ISO 8601, independent of the display time zone. */
        [[nodiscard]] std::string ToString_UTC() const;

        /** @brief True when the display-zone calendar date is Monday through Friday. */
        [[nodiscard]] bool IsWeekday() const;

        static DateTime GetCurrentDateTime(const bool& newYorkTime = false);
        static DateTime GetCurrentDateTime(TimeZone zone);

        /** @brief The current time of day, one calendar day earlier. */
        static DateTime GetYesterdayDateTime(const bool& newYorkTime = false);
        static DateTime GetYesterdayDateTime(TimeZone zone);

        /**
         * @brief Step the calendar date by one day, keeping the wall-clock time of day.
         *
         * @throws std::out_of_range If the result leaves years 1..32767.
         */
        void NextDay();
        void PreviousDay();

        /**
         * @brief Compare with another DateTime.
         *
         * @param dt Value to compare with.
         * @param dayOnly When true, compare only each object's display-zone year, month and day,
         *        so the two values may use different zones. When false, compare the instant to the millisecond.
         */
        [[nodiscard]] bool Equal(const DateTime &dt, const bool &dayOnly = false) const;

        // OPERATORS

        // Ordering compares instants to the millisecond, regardless of display zone.
        [[nodiscard]] bool operator<(const DateTime &dt) const;
        [[nodiscard]] bool operator>(const DateTime &dt) const;
        [[nodiscard]] bool operator<=(const DateTime &dt) const;
        [[nodiscard]] bool operator>=(const DateTime &dt) const;

        /**
         * @brief Number of calendar days from dt to this date.
         *
         * Uses only each object's display-zone year, month and day; the time of day is ignored.
         */
        [[nodiscard]] long operator-(const DateTime &dt) const;

    private:
        // MEMBERS

        /** @brief Whole seconds since the Unix epoch, floored (source of truth with Millisecond). */
        UnixTimestamp Timestamp;

        // Calendar view of Timestamp in Zone; recomputed whenever Timestamp changes.
        std::uint16_t Year;
        std::uint8_t Month;
        std::uint8_t Day;
        std::uint8_t Hour;
        std::uint8_t Minute;
        std::uint8_t Second;

        /** @brief Display zone that the calendar fields are expressed in. */
        TimeZone Zone;

        /** @brief Fraction of the second in 0..999, kept apart so second-based APIs stay whole. */
        std::uint16_t Millisecond{0};

        // METHODS

        /** @brief Derive the calendar fields from Timestamp, validating the supported range. */
        void CalculateCalendarFromTimestamp();

        /** @brief Derive Timestamp from the calendar fields, validating them first. */
        void CalculateTimestampFromCalendar();

        /** @brief Replace the calendar fields as one validated edit, retaining Zone and Millisecond. */
        void SetCalendar(std::uint16_t year, std::uint8_t month, std::uint8_t day,
                         std::uint8_t hour, std::uint8_t minute, std::uint8_t second);

        /** @brief Move the calendar date by a signed number of days, keeping the time of day. */
        void StepDays(int dayCount);
    };

    /**
     * @brief Holds the beginning and end of a date-time interval.
     */
    struct DateTimeRange {
        // MEMBERS

        DateTime Begin;
        DateTime End;
    };

}
