/* Start-time classification of librdkafka errors (C and C++). */
#pragma once
#include <librdkafka/rdkafka.h>

/* the broker may come later: retry. Anything else (TLS, SASL, authorization, fatal) is a
 * settings error. */
static inline int dxs_kafka_err_transient(int err)
{
    switch (err) {
    case RD_KAFKA_RESP_ERR__TRANSPORT:
    case RD_KAFKA_RESP_ERR__ALL_BROKERS_DOWN:
    case RD_KAFKA_RESP_ERR__RESOLVE:
    case RD_KAFKA_RESP_ERR__TIMED_OUT:
    case RD_KAFKA_RESP_ERR__MSG_TIMED_OUT:
        return 1;
    default:
        return 0;
    }
}
