// jsonutil.hpp
// Wrapper around nlohmann::json that reports lookup and conversion failures as
// standard exceptions with readable messages.

#pragma once

#include "nlohmann/json.hpp"

#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>

namespace Common {

    /**
     * @brief Utility class for accessing and manipulating a JSON structure.
     *
     * Holds its own copy of the JSON value; At() returns copies of nested values,
     * so modifying a result does not modify the parent.
     */
    class JsonUtility {
    public:
        // CONSTRUCTOR

        /** @brief Construct an empty JSON object. */
        JsonUtility() : JsonData(nlohmann::json::object()) {}

        /**
         * @brief Construct from a JSON string.
         *
         * @param jsonString JSON data represented as a string.
         *
         * @throws std::invalid_argument If the string contains invalid JSON.
         */
        explicit JsonUtility(const std::string& jsonString) {
            try {
                JsonData = nlohmann::json::parse(jsonString);
            }
            catch (const nlohmann::json::parse_error& e) {
                throw std::invalid_argument(
                    "Invalid JSON string: " + std::string(e.what())
                );
            }
        }

        // METHODS

        /**
         * @brief Construct from an existing JSON value.
         *
         * @param jsonData Existing JSON data.
         *
         * @return A JsonUtility containing the provided JSON data.
         */
        static JsonUtility FromJson(const nlohmann::json& jsonData) {
            return JsonUtility(jsonData, JsonTag{});
        }

        /**
         * @brief Construct by reading JSON from a file.
         *
         * @param path Path to the JSON file.
         *
         * @return A JsonUtility containing the JSON data from the file.
         *
         * @throws std::runtime_error If the file cannot be opened.
         * @throws std::invalid_argument If the file contains invalid JSON.
         */
        static JsonUtility FromFile(const std::filesystem::path& path) {
            std::ifstream file(path);

            if (file.is_open() == false) {
                throw std::runtime_error(
                    "Unable to open JSON file: " + path.string()
                );
            }

            try {
                nlohmann::json jsonData = nlohmann::json::parse(file);
                return JsonUtility(jsonData, JsonTag{});
            }
            catch (const nlohmann::json::parse_error& e) {
                throw std::invalid_argument(
                    "Invalid JSON file '" + path.string() + "': "
                    + std::string(e.what())
                );
            }
        }

        /** @brief Test for a key without copying or converting its value (including null). */
        bool Contains(const std::string& key) const { return JsonData.contains(key); }

        /** @brief Inspect the root value; use At(key) to inspect a nested value. */
        bool IsNumber() const noexcept { return JsonData.is_number(); }
        bool IsBoolean() const noexcept { return JsonData.is_boolean(); }
        bool IsNull() const noexcept { return JsonData.is_null(); }
        bool IsString() const noexcept { return JsonData.is_string(); }
        bool IsArray() const noexcept { return JsonData.is_array(); }
        bool IsObject() const noexcept { return JsonData.is_object(); }

        /**
         * @brief Set a value associated with a key.
         *
         * @tparam K Type of the JSON key.
         * @tparam V Type of the JSON value.
         *
         * @param key JSON key.
         * @param value JSON value.
         *
         * @throws std::invalid_argument If the key or value cannot be stored.
         */
        template<typename K, typename V>
        void Set(const K& key, const V& value) {
            try {
                JsonData[key] = value;
            }
            catch (const nlohmann::json::type_error& e) {
                throw std::invalid_argument(
                    "Invalid JSON key or value: " + std::string(e.what())
                );
            }
        }

        /**
         * @brief Get a value associated with a key.
         *
         * @tparam T Type to convert the JSON value to.
         *
         * @param key JSON key.
         *
         * @return The value associated with the key.
         *
         * @throws std::out_of_range If the key does not exist.
         * @throws std::invalid_argument If the JSON value cannot be converted to T.
         */
        template<typename T>
        T Get(const std::string& key) const {
            if (JsonData.contains(key) == false) {
                throw std::out_of_range(
                    "Key '" + key + "' not found in JSON data."
                );
            }

            try {
                return JsonData.at(key).get<T>();
            }
            catch (const nlohmann::json::type_error& e) {
                throw std::invalid_argument(
                    "Type error for key '" + key + "': "
                    + std::string(e.what())
                );
            }
        }

        /**
         * @brief Get the root JSON value.
         *
         * @tparam T Type to convert the JSON value to.
         *
         * @return The root JSON value converted to T.
         *
         * @throws std::invalid_argument If the JSON value cannot be converted to T.
         */
        template<typename T>
        T Get() const {
            try {
                return JsonData.get<T>();
            }
            catch (const nlohmann::json::type_error& e) {
                throw std::invalid_argument(
                    "JSON type error: " + std::string(e.what())
                );
            }
        }

        /**
         * @brief Attempt to get a value associated with a key.
         *
         * @tparam T Type to convert the JSON value to.
         *
         * @param key JSON key.
         * @param out Output variable to receive the value.
         *
         * @return true if the key exists and the value can be converted to T,
         *         otherwise false (out is left unchanged).
         */
        template<typename T>
        bool TryGet(const std::string& key, T& out) const {
            if (JsonData.contains(key) == false) {
                return false;
            }

            try {
                out = JsonData.at(key).get<T>();
                return true;
            }
            catch (const nlohmann::json::type_error&) {
                return false;
            }
        }

        /**
         * @brief Access an element of a JSON array by index.
         *
         * @param index Array index.
         *
         * @return JsonUtility containing the selected array element.
         *
         * @throws std::runtime_error If the JSON value is not an array.
         * @throws std::out_of_range If the index is outside the array bounds.
         */
        JsonUtility At(std::size_t index) const {
            if (JsonData.is_array() == false) {
                throw std::runtime_error(
                    "JSON Error: Value is not an array."
                );
            }

            if (index >= JsonData.size()) {
                throw std::out_of_range(
                    "JSON Error: Array index out of range."
                );
            }

            return JsonUtility(JsonData.at(index), JsonTag{});
        }

        /**
         * @brief Access a JSON value by key.
         *
         * @param key JSON key.
         *
         * @return JsonUtility containing the selected JSON value.
         *
         * @throws std::out_of_range If the key does not exist.
         */
        JsonUtility At(const std::string& key) const {
            if (JsonData.contains(key) == false) {
                throw std::out_of_range(
                    "JSON Error: Key '" + key + "' not found in JSON data."
                );
            }

            return JsonUtility(JsonData.at(key), JsonTag{});
        }

        /**
         * @brief Remove a value associated with a key.
         *
         * @param key JSON key.
         * @return true if the key was removed.
         * @return false if the key did not exist.
         */
        bool Erase(const std::string& key) {
            if (JsonData.contains(key) == false) {
                return false;
            }

            JsonData.erase(key);
            return true;
        }

        /**
         * @brief Serialize the JSON data to a compact (unindented) string.
         *
         * @return JSON data represented as a string.
         */
        std::string ToString() const {
            return JsonData.dump();
        }

    private:
        // MEMBERS

        /**
         * @brief Tag type used to construct JsonUtility from existing JSON data.
         *
         * A plain constructor taking nlohmann::json would make calls such as
         * JsonUtility("{}") ambiguous with the parsing std::string constructor,
         * since a string literal converts to either type.
         */
        struct JsonTag {};

        /** @brief The wrapped JSON value; may be any JSON type, not only an object. */
        nlohmann::json JsonData;

        // CONSTRUCTOR

        /**
         * @brief Construct from an existing JSON object internally.
         *
         * @param jsonData Existing JSON data.
         * @param tag Internal constructor tag.
         */
        JsonUtility(const nlohmann::json& jsonData, JsonTag)
            : JsonData(jsonData) {}
    };

}
