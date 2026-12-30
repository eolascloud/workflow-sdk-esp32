#ifdef ARDUINO_ARCH_ESP32

#include "Platform.h"

#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <esp_heap_caps.h>
#include <esp_idf_version.h>
#include <esp_system.h>
#include <esp_task_wdt.h>
#include <esp_timer.h>
#include <lwip/netif.h>
#include <mbedtls/md.h>
#include <mbedtls/platform.h>
#include <mbedtls/version.h>
#include <time.h>

#if ESP_ARDUINO_VERSION_MAJOR >= 3
#include <esp_random.h>
#endif
#if MBEDTLS_VERSION_MAJOR >= 4 // Arduino core 4
#include <psa/crypto.h>
#endif

// Root certificates that ship inside the Arduino core (the Mozilla set).
extern const uint8_t eolasCaBundleStart[] asm("_binary_x509_crt_bundle_start");
extern const uint8_t eolasCaBundleEnd[] asm("_binary_x509_crt_bundle_end");

namespace eolas_sdk
{
namespace
{
constexpr unsigned long kHandshakeSeconds = 20; // a slow chip needs about four for the server's certificates

template <typename ClientType>
class ClientTransport : public Transport
{
public:
  bool connect(const String &host, uint16_t port, uint32_t timeoutMs) override
  {
    if (!client.connect(host.c_str(), port, static_cast<int32_t>(timeoutMs)))
    {
      return false;
    }
    client.setNoDelay(true);
    return true;
  }
  int available() override { return client.available(); }
  int read(uint8_t *buffer, size_t size) override { return client.read(buffer, size); }
  bool write(const uint8_t *data, size_t size) override
  {
    size_t sent = 0;
    while (sent < size)
    {
      const size_t n = client.write(data + sent, size - sent);
      if (n == 0)
      {
        return false;
      }
      sent += n;
    }
    return true;
  }
  bool connected() override { return client.connected(); }
  void stop() override { client.stop(); }
  String error() override { return String(); }

  ClientType client;
};

// A TLS connection wants two blocks of 16 KB, and the core takes them from internal memory, where a
// board with a screen or a camera has none that large left ("SSL - Memory allocation failed").
// With PSRAM they go there. Small ones stay in internal memory, which is faster.
void *tlsCalloc(size_t count, size_t size)
{
  constexpr size_t kSmall = 1024;
  constexpr uint32_t kInternal = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT, kExternal = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
  const bool small = size == 0 || count <= kSmall / size;
  void *pointer = heap_caps_calloc(count, size, small ? kInternal : kExternal);
  return pointer ? pointer : heap_caps_calloc(count, size, small ? kExternal : kInternal);
}

void useBigMemoryForTls()
{
#ifdef MBEDTLS_PLATFORM_MEMORY
  // Both this and the default allocate from the same heap: what was allocated before can still be freed.
  static const bool once = hasPsram() && mbedtls_platform_set_calloc_free(tlsCalloc, heap_caps_free) == 0;
  (void)once;
#endif
}

// Checking a certificate chain is seconds of calculations without a pause, and the watchdog restarts
// the board when a core's idle task doesn't run for 5 seconds. So it doesn't watch them meanwhile.
// Tasks that a sketch has put under the watchdog itself stay there.
class LongCalculation
{
public:
  LongCalculation()
  {
    for (int core = 0; core < portNUM_PROCESSORS; ++core)
    {
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 2, 0)
      const TaskHandle_t idle = xTaskGetIdleTaskHandleForCore(core);
#else
      const TaskHandle_t idle = xTaskGetIdleTaskHandleForCPU(core);
#endif
      const bool watched = idle && esp_task_wdt_status(idle) == ESP_OK && esp_task_wdt_delete(idle) == ESP_OK;
      _idle[core] = watched ? idle : nullptr;
    }
  }
  ~LongCalculation()
  {
    for (const TaskHandle_t idle : _idle)
    {
      if (idle)
      {
        esp_task_wdt_add(idle);
      }
    }
  }
  LongCalculation(const LongCalculation &) = delete;
  LongCalculation &operator=(const LongCalculation &) = delete;

private:
  TaskHandle_t _idle[portNUM_PROCESSORS];
};

class TlsTransport : public ClientTransport<WiFiClientSecure>
{
public:
  explicit TlsTransport(const Tls &tls)
  {
    useBigMemoryForTls();
    if (tls.insecure)
    {
      client.setInsecure();
    }
    else if (tls.caCert)
    {
      client.setCACert(tls.caCert);
    }
    else
    {
#if ESP_ARDUINO_VERSION >= ESP_ARDUINO_VERSION_VAL(3, 1, 0)
      client.setCACertBundle(eolasCaBundleStart, eolasCaBundleEnd - eolasCaBundleStart);
#else
      client.setCACertBundle(eolasCaBundleStart);
#endif
    }
  }
  bool connect(const String &host, uint16_t port, uint32_t timeoutMs) override
  {
    const LongCalculation undisturbed;
    client.setHandshakeTimeout(kHandshakeSeconds); // the core waits two minutes for an answer that got lost
    return ClientTransport<WiFiClientSecure>::connect(host, port, timeoutMs);
  }
  String error() override
  {
    char text[128] = "";
    return client.lastError(text, sizeof(text)) ? String(text) : String();
  }
};

void taskEntry(void *argument)
{
  std::unique_ptr<std::function<void()>> body(static_cast<std::function<void()> *>(argument));
  (*body)();
  body.reset();
  vTaskDelete(nullptr);
}
} // namespace

std::unique_ptr<Transport> newTransport(bool secure, const Tls &tls)
{
  if (secure)
  {
    return std::unique_ptr<Transport>(new TlsTransport(tls));
  }
  return std::unique_ptr<Transport>(new ClientTransport<WiFiClient>());
}

bool networkUp()
{
  const struct netif *net = netif_default;
  return net && netif_is_up(net) && netif_is_link_up(net) && !ip_addr_isany(&net->ip_addr);
}

uint64_t uptimeMs()
{
  return static_cast<uint64_t>(esp_timer_get_time()) / 1000;
}

uint32_t systemTime()
{
  return static_cast<uint32_t>(time(nullptr));
}

uint32_t randomNumber()
{
  return esp_random();
}

bool hasPsram()
{
  return heap_caps_get_total_size(MALLOC_CAP_SPIRAM) > 0;
}

void *bigAlloc(size_t size)
{
  void *pointer = hasPsram() ? heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) : nullptr;
  return pointer ? pointer : malloc(size);
}

void *bigRealloc(void *pointer, size_t size)
{
  void *moved = hasPsram() ? heap_caps_realloc(pointer, size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) : nullptr;
  return moved ? moved : realloc(pointer, size);
}

void bigFree(void *pointer)
{
  free(pointer);
}

#if MBEDTLS_VERSION_MAJOR >= 4
void hmacSha256(const uint8_t *key, size_t keyLength, const uint8_t *data, size_t length, uint8_t out[32])
{
  memset(out, 0, 32); // if anything fails, a signature that Eolas Cloud refuses
  psa_key_attributes_t attributes = PSA_KEY_ATTRIBUTES_INIT;
  psa_set_key_type(&attributes, PSA_KEY_TYPE_HMAC);
  psa_set_key_usage_flags(&attributes, PSA_KEY_USAGE_SIGN_MESSAGE);
  psa_set_key_algorithm(&attributes, PSA_ALG_HMAC(PSA_ALG_SHA_256));
  psa_key_id_t id = PSA_KEY_ID_NULL;
  size_t written = 0;
  if (psa_crypto_init() == PSA_SUCCESS && psa_import_key(&attributes, key, keyLength, &id) == PSA_SUCCESS)
  {
    psa_mac_compute(id, PSA_ALG_HMAC(PSA_ALG_SHA_256), data, length, out, 32, &written);
    psa_destroy_key(id);
  }
}

void sha1(const uint8_t *data, size_t length, uint8_t out[20])
{
  size_t written = 0;
  psa_crypto_init();
  psa_hash_compute(PSA_ALG_SHA_1, data, length, out, 20, &written);
}
#else
void hmacSha256(const uint8_t *key, size_t keyLength, const uint8_t *data, size_t length, uint8_t out[32])
{
  mbedtls_md_hmac(mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), key, keyLength, data, length, out);
}

void sha1(const uint8_t *data, size_t length, uint8_t out[20])
{
  mbedtls_md(mbedtls_md_info_from_type(MBEDTLS_MD_SHA1), data, length, out);
}
#endif

bool startTask(std::function<void()> body, uint32_t stackSize, uint32_t priority, int core)
{
  auto *argument = new std::function<void()>(std::move(body));
  const BaseType_t where = core < 0 ? tskNO_AFFINITY : core;
  if (xTaskCreatePinnedToCore(taskEntry, "eolas", stackSize, argument, priority, nullptr, where) != pdPASS)
  {
    delete argument;
    return false;
  }
  return true;
}

void *currentTask()
{
  return xTaskGetCurrentTaskHandle();
}
} // namespace eolas_sdk

#endif // ARDUINO_ARCH_ESP32
