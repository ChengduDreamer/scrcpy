#pragma once
#include <algorithm>
#include <string>
#include <fstream>
#include <map>
#include <set>
#include <mutex>
#include <atomic>
#include <functional>
#include <condition_variable>
#include <vector>
#include <asio2/asio2.hpp>
#include "mirror_message.pb.h"
#include "staged_upload.h"
#include <chrono>


namespace tc {

    constexpr uint64_t kSingleBufferSize = 1024 * 64;
    // Both directions share the ADB forward. Match the bundled Windows SDK.
    constexpr uint64_t kFileWindowPackets = 8;
    constexpr uint64_t kFileAckInterval = 4;
    static_assert(kFileAckInterval > 0 && kFileAckInterval < kFileWindowPackets);
    constexpr char kWritePending[] = "write-pending";
    constexpr char kReadPending[] = "read-pending";
    // Match the PC window. Only valid progress earns a second 5 s wait.
    constexpr auto kFileProgressGrace = std::chrono::seconds(10);

    // A real data packet resets the idle clock. Storage notices can only
    // extend the grace period while fresh, with a hard limit per packet.
    inline std::chrono::steady_clock::time_point storageDeadline(
            std::chrono::steady_clock::time_point start, std::chrono::steady_clock::time_point notice) {
        using namespace std::chrono;
        if (notice <= start) return start + seconds(14);
        return std::clamp(notice + kFileProgressGrace, start + seconds(14), start + seconds(60));
    }

	class FileUploadTask {
	public:
		enum class EFileUploadState {
			kNoStart, //未开始
			kUploading, 
			kUnknownError, // 未知错误
			kFailedOpen, // 打开文件失败
			kFailedWrite,    // 写文件出错
			kCancel,         // 用户取消
			kDirFailedCreate,// 目录创建失败
			kFailedVerify,   // 校验失败
			kSuccess,        // 上传成功
			kPacketLoss,     // 发生了丢包
		};
		std::string task_id_;
		std::string src_file_path_;
		std::string target_file_path_;
        StagedUpload staging_;
		bool replace_existing_ = false;
        std::string stream_id_;
        std::chrono::steady_clock::time_point updated_;
        std::chrono::steady_clock::time_point source_reading_at_{};
        uint64_t expected_size_ = 0;
        uint64_t next_index_ = 0;
	};

	class FileDownloadTask {
	public:
		enum class EFileDownloadState {
			kNoStart, //未开始
			kDownloading,
			kUnknownError, // 未知错误
			kNoExists,     // 文件不存在
			kFailedOpen,   // 打开文件失败
			kFailedRead,   // 读文件出错
			kCancel,       // 用户取消
			kEnd,          // 读取完成
		};
	};

	class FileTransmitImpl {
	public:
		FileTransmitImpl();
		~FileTransmitImpl();

		using UploadResponseFuncType = std::function<void(const std::string& stream_id, tc::FileTransRespUpload*)>;

        // 开始下载
        using DownloadBeginFuncType = std::function<void(const std::string& task_id, const std::string& device_id, const std::string& stream_id, const std::string& file_path)>;
        // 下载结束
        using DownloadEndFuncType = std::function<void(const std::string& task_id, const std::string& device_id, const std::string& stream_id, const std::string& file_path)>;
        // 用户取消下载
        using DownloadCanceledByUserFuncType = std::function<void(const std::string& task_id, const std::string& device_id, const std::string& stream_id)>;
        // 下载失败
		using DownloadExceptFuncType = std::function<void(const std::string& task_id, const std::string& device_id, const std::string& stream_id, tc::FileTransRespDownload*)>;

		using SendDataPacketFuncType = std::function<bool(const std::string& stream_id, std::shared_ptr<tc::Message>)>;

		using SendFileTransDataPacketResponseFuncType = std::function<bool(const std::string& stream_id, std::shared_ptr<tc::Message>)>;

        //
        using OnUploadTaskCreatedType = std::function<void(const std::string& task_id, const std::string& device_id, const std::string& src_path, const std::string& dst_path)>;

		void HandleUpload(const std::string& device_id, const std::string& stream_id, tc::FileTransDataPacket data_packet, bool replaceExisting);

        bool RegisterDownload(const std::string& id);
        void MarkUploadCancelled(const std::string& id);
		void HandleDownload(const std::string& device_id, const std::string& stream_id, const std::string& download_path, const std::string& save_path, const std::string& task_id);
		
		void HandleSaveFileException(const std::string& stream_id, tc::FileTransSaveFileException data_packet);

		// FIX-7 修复：处理 PC 下发的取消指令（kCancelDownload/kCancelUpload）。
		// is_download=true 取消下载发送循环；false 防御性结束上传任务。
		void HandleCancelTransmit(const std::string& task_id, bool is_download);

        void HandleFileTransDataPacketResponse(const FileTransDataPacketResponse& response,
                                              const std::string& notice, const std::string& stream);

		void OnConnectionLost();

		//将 文件流 对象保存起来, 因为要持续写文件
		std::mutex id_with_upload_task_mutex_;
		std::map<std::string, std::shared_ptr<FileUploadTask>> id_with_upload_task_;
        std::map<std::string, std::chrono::steady_clock::time_point> finished_uploads_;

        // 上传
		UploadResponseFuncType upload_resp_func_ = nullptr;
        // 下载
        DownloadBeginFuncType download_begin_func_ = nullptr;
        DownloadEndFuncType  download_end_func_ = nullptr;
        DownloadCanceledByUserFuncType download_canceled_func_ = nullptr;
		DownloadExceptFuncType download_except_func_ = nullptr;

		SendDataPacketFuncType send_data_packet_func_ = nullptr;

		SendFileTransDataPacketResponseFuncType send_file_trans_data_packet_response_func_ = nullptr;

        OnUploadTaskCreatedType upload_task_created_func_ = nullptr;

		void SetMaxSpeedBybitPerSecond(uint64_t speed);

		uint64_t GetMaxSpeedBybitPerSecond();
	private:
		void call_upload_callback(const std::string& stream_id, const std::string& task_id, FileUploadTask::EFileUploadState state);

		// 有异常的时候才会调用call_download_callback， 没有异常的话 直接发送下载数据包了
		void call_download_callback(const std::string& device_id, const std::string& stream_id, const std::string& task_id, FileDownloadTask::EFileDownloadState state);

        void ExpireUploads();
        void NotifySlowStorage();
        // The upload worker may be blocked in a filesystem call while
        // holding the task registry lock. Keep its progress independent.
        std::mutex write_mutex_;
        std::set<std::string> cancelled_uploads_; // until the serial worker reaches the cancel message
        std::string writing_id_, writing_stream_;
        uint64_t writing_index_ = 0;
        std::chrono::steady_clock::time_point writing_since_{};
		int AddTimer(const std::chrono::milliseconds& duration, const std::function<void()>& func) {
			const int id = ++next_timer_id_;
            asio_timer_.start_timer(id, duration, func);
            return id;
		}
		void StopTimer(int timer_id) {
			asio_timer_.stop_timer(timer_id);
		}
		std::atomic_int next_timer_id_ = -1;
		asio2::iopool io_ctx_;
		asio2::timer asio_timer_;


		// 限速设计:
		//const uint64_t single_buffer_size_ = 1024 * 64;
		// MB / 100ms
		const uint64_t kMaxSpeedByMBPer100ms = 4 * 1 * 1000 * 1000;
		std::atomic<uint64_t> speed_by_MB_per_100ms_ = 4 * 1 * 1000 * 1000;

		std::atomic<uint64_t> speed_by_bit_per_1000ms_ = 10 * 50 * 1 * 1000 * 1000;

		std::atomic<int64_t> token_bucket_ = { 0 };
		// Rate credits can accumulate while stalled. Outstanding data is limited separately.
		static constexpr int64_t kTokenBucketCap = 256;
		void GrantTokenBucket();
		void ResetTokenBucket();
		// BUG-3：安全消费一个令牌，仅当 token>0 时 CAS 递减，避免超时退出后仍 -- 致负值。
		bool TryConsumeToken();
		std::mutex grant_token_mutex_;
		std::condition_variable grant_token_cv_;

		// 链路是否可用（单一职责：供 token/背压等待谓词短路退出）。
		// BUG-3/BUG-4：断连或取消时置 false，让阻塞在令牌桶/背压上的下载发送循环及时退出。
		std::atomic<bool> connection_active_{true};

        struct DownloadWindow {
            uint64_t submitted = 0;
            uint64_t acknowledged = 0;
            uint64_t pending = 0;
            bool cancelled = false;
            std::chrono::steady_clock::time_point acknowledgedAt{};
            std::chrono::steady_clock::time_point pendingAt{};
            std::chrono::steady_clock::time_point readingSince{};
            std::string stream;

            // A progress notice is not an ACK. Only a live storage worker can
            // extend the 14 s grace, at most 10 s past its last notice and never
            // beyond one minute from the start of this particular blocked wait.
            std::chrono::steady_clock::time_point deadline(
                    std::chrono::steady_clock::time_point start) const {
                using namespace std::chrono;
                if (acknowledgedAt > start) start = acknowledgedAt;
                if (pending <= acknowledged) {
                    const auto silent = start + seconds(5);
                    return acknowledged ? std::max(silent, acknowledgedAt + kFileProgressGrace) : silent;
                }
                return storageDeadline(start, pendingAt);
            }
        };
        std::map<std::string, DownloadWindow> downloads_;

		// MediaScanner 批量刷新：上传成功的文件先收集，静默 1.5s 无新成功后
		// 一次性扫描（文件夹递归传输不会每个文件触发一次媒体库扫描）。
		// 三个成员均由 pending_scan_mutex_ 保护。
		void ScheduleMediaScan(const std::string& file_path);
		void FlushPendingMediaScan();
		std::mutex pending_scan_mutex_;
		std::vector<std::string> pending_scan_paths_;
		int scan_timer_id_ = -1;
	};

}
