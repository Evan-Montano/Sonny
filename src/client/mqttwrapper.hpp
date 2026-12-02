// mqttwrapper.hpp
// A simple wrapper around the Paho MQTT client that keeps broker details out of feature code.

#pragma once

#include <chrono>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string>

namespace Client {

    /**
     * @brief Thrown when the broker or transport rejects an MQTT operation.
     * Carries the broker/library reason code so callers can decide whether a retry can help.
     */
    class MqttException : public std::runtime_error {
    public:
        // CONSTRUCTOR
        MqttException(const std::string& message, int reasonCode)
            : std::runtime_error(message), ReasonCode(reasonCode) {}

        // MEMBERS

        /**
         * @brief Value of mqtt::exception::get_reason_code(): an MQTT v5 reason code, or Paho's return code when
         * that is >= 128. Per the Paho C++ sources, MQTT 3.1.1 CONNACK refusals (1-5) and negative Paho errors arrive as 0.
         */
        const int ReasonCode;
    };

    /**
     * @brief Connection settings applied when a client connects to the broker.
     */
    struct MqttConnectOptions {
        // MEMBERS

        std::string UserName;
        std::string Password;

        /**
         * @brief Maximum silence before the client pings the broker and the broker drops an unresponsive client.
         */
        std::chrono::seconds KeepAlive{30};

        /**
         * @brief Ask the broker to discard any session state (subscriptions, queued messages) from earlier connections.
         */
        bool CleanSession = true;

        /**
         * @brief Verify the broker certificate to reject untrusted endpoints.
         */
        bool VerifyServerCertificate = true;
    };

    using MqttMessageHandler = std::function<void(const std::string& topic, const std::string& payload)>;
    using MqttConnectionLostHandler = std::function<void()>;

    /**
     * @brief Owns one MQTT 3.1.1 client connection and forwards broker events to the registered handlers.
     * Handlers run on the Paho callback thread, so they should be set before Connect() and stay cheap.
     * The handlers are not synchronized: replacing one while connected is a data race.
     */
    class MqttWrapper {
    public:
        // CONSTRUCTOR

        /**
         * @brief Create a disconnected client. Nothing is sent until Connect().
         *
         * @param serverUri Broker address, e.g. "ssl://host:port".
         * @param clientId MQTT client ID presented to the broker.
         * @throws MqttException If Paho rejects the URI or client ID.
         */
        MqttWrapper(std::string serverUri, std::string clientId);

        MqttWrapper(const MqttWrapper&) = delete;
        MqttWrapper& operator=(const MqttWrapper&) = delete;

        // DESTRUCTOR
        ~MqttWrapper();

        // METHODS

        /**
         * @brief Set the handler invoked for every message received from the broker.
         */
        void SetMessageHandler(MqttMessageHandler handler);

        /**
         * @brief Set the handler invoked when an established connection drops unexpectedly.
         */
        void SetConnectionLostHandler(MqttConnectionLostHandler handler);

        /**
         * @brief Connect to the broker and block until it acknowledges the connection.
         *
         * @throws MqttException If the broker rejects the connection or the transport fails.
         */
        void Connect(const MqttConnectOptions& options);

        /**
         * @brief Disconnect from the broker and block until the disconnect completes.
         *
         * @throws MqttException If the disconnect fails.
         */
        void Disconnect();

        /**
         * @brief Check whether the connection is established and has not been reported lost.
         */
        bool IsConnected() const;

        const std::string& GetServerUri() const;
        const std::string& GetClientId() const;

    private:
        // MEMBERS

        /**
         * @brief Holds the Paho client so Paho headers stay out of this header; defined in the .cpp.
         */
        class Impl;

        std::string ServerUri;
        std::string ClientId;
        std::unique_ptr<Impl> Implementation;
    };

}
