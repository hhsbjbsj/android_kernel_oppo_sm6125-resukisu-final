#include <aidl/android/hardware/bluetooth/BnBluetoothHci.h>
#include <aidl/android/hardware/bluetooth/IBluetoothHciCallbacks.h>
#include <aidl/android/hardware/bluetooth/Status.h>
#include <android/binder_manager.h>
#include <android/binder_process.h>
#include <android/log.h>

#include <errno.h>
#include <poll.h>
#include <stdint.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#define LOG_TAG "pchm30_bt_hci"
#define ALOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)
#define ALOGW(...) __android_log_print(ANDROID_LOG_WARN, LOG_TAG, __VA_ARGS__)
#define ALOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)

#ifndef AF_BLUETOOTH
#define AF_BLUETOOTH 31
#endif
#ifndef BTPROTO_HCI
#define BTPROTO_HCI 1
#endif
#ifndef HCI_CHANNEL_RAW
#define HCI_CHANNEL_RAW 0
#endif
#ifndef HCI_CHANNEL_USER
#define HCI_CHANNEL_USER 1
#endif
#ifndef HCIDEVDOWN
#define HCIDEVDOWN _IOW('H', 202, int)
#endif

struct sockaddr_hci_compat {
    sa_family_t hci_family;
    unsigned short hci_dev;
    unsigned short hci_channel;
};

namespace {

using ::aidl::android::hardware::bluetooth::BnBluetoothHci;
using ::aidl::android::hardware::bluetooth::IBluetoothHciCallbacks;
using ::aidl::android::hardware::bluetooth::Status;
using ::ndk::ScopedAStatus;

static constexpr uint8_t kHciCommandPkt = 0x01;
static constexpr uint8_t kHciAclDataPkt = 0x02;
static constexpr uint8_t kHciScoDataPkt = 0x03;
static constexpr uint8_t kHciEventPkt   = 0x04;
static constexpr uint8_t kHciIsoDataPkt = 0x05;

class Pchm30BluetoothHci : public BnBluetoothHci {
  public:
    Pchm30BluetoothHci() = default;
    ~Pchm30BluetoothHci() override { closeInternal(); }

    ScopedAStatus initialize(const std::shared_ptr<IBluetoothHciCallbacks>& cb) override {
        std::lock_guard<std::mutex> lk(mu_);
        if (!cb) {
            return ScopedAStatus::fromServiceSpecificError(static_cast<int32_t>(Status::UNKNOWN));
        }
        if (hci_fd_ >= 0) {
            ALOGW("initialize() called while already open; closing previous session");
            closeLocked();
        }

        // Ensure hci0 is DOWN before binding HCI_CHANNEL_USER (required by Linux kernel net/bluetooth)
        int raw_fd = socket(AF_BLUETOOTH, SOCK_RAW | SOCK_CLOEXEC, BTPROTO_HCI);
        if (raw_fd >= 0) {
            (void)ioctl(raw_fd, HCIDEVDOWN, 0);
            ::close(raw_fd);
        }

        int fd = -1;
        for (int attempt = 0; attempt < 20; ++attempt) {
            fd = socket(AF_BLUETOOTH, SOCK_RAW | SOCK_CLOEXEC, BTPROTO_HCI);
            if (fd < 0) {
                ALOGE("socket(AF_BLUETOOTH) failed: %s", strerror(errno));
                break;
            }
            sockaddr_hci_compat addr{};
            addr.hci_family = AF_BLUETOOTH;
            addr.hci_dev = 0;
            addr.hci_channel = HCI_CHANNEL_USER;
            if (bind(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) == 0) {
                break;
            }
            int err = errno;
            ::close(fd);
            fd = -1;
            if (attempt == 0 || attempt == 19) {
                ALOGW("bind(hci0, HCI_CHANNEL_USER) attempt %d failed: %s", attempt, strerror(err));
            }
            usleep(100000);
        }

        if (fd < 0) {
            ALOGE("Failed to open hci0 HCI_CHANNEL_USER");
            cb->initializationComplete(Status::UNABLE_TO_OPEN_INTERFACE);
            return ScopedAStatus::ok();
        }

        hci_fd_ = fd;
        cb_ = cb;
        running_ = true;
        rx_thread_ = std::thread([this]() { rxLoop(); });

        ALOGI("Opened Linux hci0 via HCI_CHANNEL_USER (fd=%d)", hci_fd_);
        cb->initializationComplete(Status::SUCCESS);
        return ScopedAStatus::ok();
    }

    ScopedAStatus sendHciCommand(const std::vector<uint8_t>& command) override {
        return sendPacket(kHciCommandPkt, command);
    }

    ScopedAStatus sendAclData(const std::vector<uint8_t>& data) override {
        return sendPacket(kHciAclDataPkt, data);
    }

    ScopedAStatus sendScoData(const std::vector<uint8_t>& data) override {
        return sendPacket(kHciScoDataPkt, data);
    }

    ScopedAStatus sendIsoData(const std::vector<uint8_t>& data) override {
        return sendPacket(kHciIsoDataPkt, data);
    }

    ScopedAStatus close() override {
        closeInternal();
        return ScopedAStatus::ok();
    }

  private:
    ScopedAStatus sendPacket(uint8_t pkt_type, const std::vector<uint8_t>& payload) {
        std::lock_guard<std::mutex> lk(tx_mu_);
        int fd = hci_fd_.load();
        if (fd < 0) return ScopedAStatus::ok();

        std::vector<uint8_t> frame;
        frame.reserve(payload.size() + 1);
        frame.push_back(pkt_type);
        frame.insert(frame.end(), payload.begin(), payload.end());

        ssize_t n = TEMP_FAILURE_RETRY(::write(fd, frame.data(), frame.size()));
        if (n < 0) {
            ALOGW("HCI write(type=0x%02x, len=%zu) failed: %s", pkt_type, payload.size(), strerror(errno));
        }
        return ScopedAStatus::ok();
    }

    void rxLoop() {
        std::vector<uint8_t> buf(4096);
        while (running_.load()) {
            int fd = hci_fd_.load();
            if (fd < 0) break;

            struct pollfd pfd{};
            pfd.fd = fd;
            pfd.events = POLLIN;
            int pr = poll(&pfd, 1, 200);
            if (pr < 0) {
                if (errno == EINTR) continue;
                ALOGW("HCI poll error: %s", strerror(errno));
                break;
            }
            if (pr == 0) continue;
            if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
                ALOGW("HCI poll revents=0x%x, exiting rxLoop", pfd.revents);
                break;
            }

            ssize_t n = TEMP_FAILURE_RETRY(::read(fd, buf.data(), buf.size()));
            if (n <= 1) {
                if (n < 0 && errno != EAGAIN) {
                    ALOGW("HCI read error: %s", strerror(errno));
                    break;
                }
                continue;
            }

            std::shared_ptr<IBluetoothHciCallbacks> cb;
            {
                std::lock_guard<std::mutex> lk(mu_);
                cb = cb_;
            }
            if (!cb) continue;

            uint8_t type = buf[0];
            std::vector<uint8_t> payload(buf.begin() + 1, buf.begin() + n);
            switch (type) {
                case kHciEventPkt:
                    cb->hciEventReceived(payload);
                    break;
                case kHciAclDataPkt:
                    cb->aclDataReceived(payload);
                    break;
                case kHciScoDataPkt:
                    cb->scoDataReceived(payload);
                    break;
                case kHciIsoDataPkt:
                    cb->isoDataReceived(payload);
                    break;
                default:
                    ALOGW("Unknown HCI packet type 0x%02x (len=%zd)", type, n);
                    break;
            }
        }
    }

    void closeInternal() {
        std::thread joiner;
        {
            std::lock_guard<std::mutex> lk(mu_);
            closeLocked(&joiner);
        }
        if (joiner.joinable()) joiner.join();
    }

    void closeLocked(std::thread* out_joiner = nullptr) {
        running_ = false;
        int fd = hci_fd_.exchange(-1);
        if (fd >= 0) {
            ::shutdown(fd, SHUT_RDWR);
            ::close(fd);
        }
        cb_.reset();
        if (out_joiner && rx_thread_.joinable()) {
            *out_joiner = std::move(rx_thread_);
        } else if (rx_thread_.joinable()) {
            rx_thread_.detach();
        }
    }

    std::mutex mu_;
    std::mutex tx_mu_;
    std::atomic<int> hci_fd_{-1};
    std::atomic<bool> running_{false};
    std::shared_ptr<IBluetoothHciCallbacks> cb_;
    std::thread rx_thread_;
};

}  // namespace

int main() {
    ALOGI("Starting PCHM30 AIDL Bluetooth IBluetoothHci/default (Linux hci0 HCI_CHANNEL_USER)");
    ABinderProcess_setThreadPoolMaxThreadCount(4);
    ABinderProcess_startThreadPool();

    auto svc = ndk::SharedRefBase::make<Pchm30BluetoothHci>();
    const std::string instance = std::string(Pchm30BluetoothHci::descriptor) + "/default";
    binder_status_t st = AServiceManager_addService(svc->asBinder().get(), instance.c_str());
    if (st != STATUS_OK) {
        ALOGE("AServiceManager_addService(%s) failed: %d", instance.c_str(), st);
        return 1;
    }
    ALOGI("Registered %s successfully!", instance.c_str());
    ABinderProcess_joinThreadPool();
    return 0;
}
