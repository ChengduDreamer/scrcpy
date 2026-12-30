#include "file_transmit_impl.h"
#include <filesystem>
#include <vector>
#include "jni_helper.h"
#include "cpp_base_lib/yk_logger.h"
#include "cpp_base_lib/time_util.h"
#include "cpp_base_lib/file.h"
#include "cpp_base_lib/data.h"
#include "cpp_base_lib/md5.h"

namespace tc {

	FileTransmitImpl::FileTransmitImpl() : io_ctx_(1), asio_timer_(io_ctx_) {
		io_ctx_.start();
        AddTimer(std::chrono::seconds(1), [this] {
            NotifySlowStorage();
            ExpireUploads();
        });
	}

	FileTransmitImpl::~FileTransmitImpl() {
		asio_timer_.stop();
		io_ctx_.stop();
	}

void FileTransmitImpl::NotifySlowStorage() {
    using namespace std::chrono;
    const auto now = steady_clock::now();
    std::string id, stream;
    uint64_t index = 0;
    const auto notify = [&](const char *notice) {
        if (id.empty() || !connection_active_ || !send_file_trans_data_packet_response_func_) return;
        auto msg = std::make_shared<Message>();
        msg->set_type(kFileTransDataPacketResponse);
        msg->set_extra(notice);
        auto *progress = msg->mutable_file_trans_data_packet_response();
        progress->set_task_id(id);
        progress->set_index(index);
        send_file_trans_data_packet_response_func_(stream, std::move(msg));
    };
    {
        std::lock_guard lock(write_mutex_);
        if (!writing_id_.empty() && now - writing_since_ >= seconds(1) && !cancelled_uploads_.count(writing_id_)) {
            id = writing_id_;
            stream = writing_stream_;
            index = writing_index_;
        }
    }
    notify(kWritePending);
    id.clear();
    {
        std::lock_guard lock(grant_token_mutex_);
        for (const auto &[key, window] : downloads_) {
            if (window.cancelled || window.readingSince == steady_clock::time_point{} ||
                now - window.readingSince < seconds(1)) continue;
            id = key;
            stream = window.stream;
            index = window.submitted;
            break;
        }
    }
    notify(kReadPending);
}

void FileTransmitImpl::ExpireUploads() {
    std::vector<std::pair<std::string, std::string>> expired;
    {
        // Do not starve the opposite direction's rate credits while a write is slow.
        std::unique_lock lock(id_with_upload_task_mutex_, std::try_to_lock);
        if (!lock) return;
        const auto now = std::chrono::steady_clock::now();
        for (auto it = finished_uploads_.begin(); it != finished_uploads_.end();) {
            if (now - it->second >= std::chrono::seconds(60)) it = finished_uploads_.erase(it);
            else ++it;
        }
        for (auto it = id_with_upload_task_.begin(); it != id_with_upload_task_.end();) {
            if (now < storageDeadline(it->second->updated_, it->second->source_reading_at_)) {
                ++it;
                continue;
            }
            expired.emplace_back(it->second->stream_id_, it->first);
            finished_uploads_[it->first] = now;
            it = id_with_upload_task_.erase(it);
        }
    }
    for (const auto &[stream, id] : expired)
        call_upload_callback(stream, id, FileUploadTask::EFileUploadState::kPacketLoss);
}

    void FileTransmitImpl::ScheduleMediaScan(const std::string& file_path) {
		std::lock_guard<std::mutex> lck{ pending_scan_mutex_ };
		pending_scan_paths_.push_back(file_path);
		// 去抖：连续传输时不断推迟，静默 1.5s 后批量扫描一次
		if (scan_timer_id_ >= 0) {
			StopTimer(scan_timer_id_);
		}
		scan_timer_id_ = AddTimer(std::chrono::milliseconds(1500), [this]() {
			FlushPendingMediaScan();
		});
	}

	void FileTransmitImpl::FlushPendingMediaScan() {
		std::vector<std::string> paths;
		{
			std::lock_guard<std::mutex> lck{ pending_scan_mutex_ };
			paths.swap(pending_scan_paths_);
			scan_timer_id_ = -1;
		}
		ScanMediaFiles(paths);
	}

void FileTransmitImpl::MarkUploadCancelled(const std::string& id) {
    // Do not wait for the task registry: its owner may be in fsync.
    std::lock_guard progress(write_mutex_);
    if (!id.empty()) cancelled_uploads_.insert(id);
}

void FileTransmitImpl::HandleUpload(const std::string& device_id, const std::string& stream_id, FileTransDataPacket packet, bool replaceExisting) {
    using State = FileUploadTask::EFileUploadState;
    const auto &id = packet.task_id();
    if (id.empty() || packet.transmit_direction() != FileTransDataPacket::kUpload) return;
    const auto index = packet.index();
    const auto &target = packet.target_file_path();
    const auto canPublish = [&] {
        std::lock_guard progress(write_mutex_);
        return connection_active_.load() && !cancelled_uploads_.count(id);
    };
    bool created = false;
    bool acknowledge = index % kFileAckInterval == 0;
    State result = State::kUnknownError;
    {
        std::lock_guard lock(id_with_upload_task_mutex_);
        if (!connection_active_ || finished_uploads_.count(id)) return;
        const auto process = [&]() -> State {
            const auto status = packet.transmit_state();
            if (status == FileTransDataPacket::kCancel || !canPublish()) return State::kCancel;
            if (status != FileTransDataPacket::kEnd && status != FileTransDataPacket::kTransmitting)
                return State::kUnknownError;
            auto it = id_with_upload_task_.find(id);
            if (it == id_with_upload_task_.end()) {
                if (index != 0) return State::kPacketLoss;
                const std::filesystem::path path(target);
                if (!path.is_absolute() || path.filename().empty() || target.find('\0') != std::string::npos)
                    return State::kFailedOpen;
                std::error_code ec;
                std::filesystem::create_directories(path.parent_path(), ec);
                if (ec) return State::kDirFailedCreate;
                auto task = std::make_shared<FileUploadTask>();
                if (!task->staging_.open(path.parent_path().string(), TrackStagedUpload)) return State::kFailedOpen;
                task->task_id_ = id;
                task->stream_id_ = stream_id;
                task->src_file_path_ = packet.src_file_path();
                task->target_file_path_ = target;
                task->replace_existing_ = replaceExisting;
                task->expected_size_ = packet.file_size();
                it = id_with_upload_task_.emplace(id, std::move(task)).first;
                created = true;
            }
            auto &task = *it->second;
            if (task.next_index_ != index || task.stream_id_ != stream_id
                || task.src_file_path_ != packet.src_file_path() || task.target_file_path_ != target
                || task.replace_existing_ != replaceExisting
                || task.expected_size_ != packet.file_size() || packet.data().size() > kSingleBufferSize)
                return State::kPacketLoss;
            if (packet.data().size() > task.expected_size_ - task.staging_.written()) return State::kFailedVerify;
            const auto remaining = task.expected_size_ - task.staging_.written() - packet.data().size();
            const bool nearEnd = remaining <= kSingleBufferSize;
            acknowledge |= nearEnd;
            if (!task.staging_.append(packet.data(), nearEnd)) return State::kFailedWrite;
            task.updated_ = std::chrono::steady_clock::now();
            ++task.next_index_;
            if (status != FileTransDataPacket::kEnd) return State::kUploading;
            if (task.staging_.written() != task.expected_size_) return State::kFailedVerify;
            if (!canPublish()) return State::kCancel;
            if (task.staging_.commit(target, task.expected_size_, task.replace_existing_, canPublish))
                return State::kSuccess;
            return canPublish() ? State::kFailedWrite : State::kCancel;
        };
        const auto started = std::chrono::steady_clock::now();
        {
            std::lock_guard progress(write_mutex_);
            writing_id_ = id;
            writing_stream_ = stream_id;
            writing_index_ = index;
            writing_since_ = started;
        }
        try {
            result = process();
        } catch (const std::exception&) {
            result = State::kUnknownError;
        }
        {
            std::lock_guard progress(write_mutex_);
            writing_id_.clear();
        }
        const auto elapsed = std::chrono::steady_clock::now() - started;
        acknowledge |= elapsed >= std::chrono::seconds(1);
        if (elapsed >= std::chrono::milliseconds(500)) {
            YK_LOGW("[Android-Upload] packet={} storage={}ms", index,
                    std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count());
        }
        if (result != State::kUploading) {
            id_with_upload_task_.erase(id);
            finished_uploads_[id] = std::chrono::steady_clock::now();
        }
    }
    if (result == State::kSuccess) ScheduleMediaScan(target);
    if (!connection_active_) return;
    if (created && upload_task_created_func_)
        upload_task_created_func_(id, device_id, packet.src_file_path(), target);
    if (result != State::kUploading) {
        call_upload_callback(stream_id, id, result);
    } else if (acknowledge && send_file_trans_data_packet_response_func_) {
        auto message = std::make_shared<Message>();
        message->set_type(kFileTransDataPacketResponse);
        auto *ack = message->mutable_file_trans_data_packet_response();
        ack->set_task_id(id);
        ack->set_index(index);
        if (!send_file_trans_data_packet_response_func_(stream_id, message)) {
            HandleCancelTransmit(id, false);
            call_upload_callback(stream_id, id, State::kPacketLoss);
        }
    }
}

    void FileTransmitImpl::call_upload_callback(const std::string& stream_id, const std::string& task_id, FileUploadTask::EFileUploadState state) {
		if (!upload_resp_func_) {
			YK_LOGE("FileTransmitImpl upload_callback_ is null.");
			return;
		}
		auto resp_upload = new tc::FileTransRespUpload();
		resp_upload->set_task_id(task_id);
		resp_upload->set_res(false);
		switch (state)
		{
		case tc::FileUploadTask::EFileUploadState::kUnknownError:
			resp_upload->set_error_cause(tc::FileTransRespUpload::kUnknow);
			YK_LOGI("[Android-Upload][{}] RESP state=kUnknownError", task_id);
			break;
		case tc::FileUploadTask::EFileUploadState::kFailedOpen:
			resp_upload->set_error_cause(tc::FileTransRespUpload::kFailedOpen);
			YK_LOGI("[Android-Upload][{}] RESP state=kFailedOpen", task_id);
			break;
		case tc::FileUploadTask::EFileUploadState::kFailedWrite:
			resp_upload->set_error_cause(tc::FileTransRespUpload::kFailedWrite);
			YK_LOGI("[Android-Upload][{}] RESP state=kFailedWrite", task_id);
			break;
		case tc::FileUploadTask::EFileUploadState::kDirFailedCreate:
			resp_upload->set_error_cause(tc::FileTransRespUpload::kDirFailedCreate);
			YK_LOGI("[Android-Upload][{}] RESP state=kDirFailedCreate", task_id);
			break;
		case tc::FileUploadTask::EFileUploadState::kFailedVerify:
			resp_upload->set_error_cause(tc::FileTransRespUpload::kFailedVerify);
			YK_LOGI("[Android-Upload][{}] RESP state=kFailedVerify", task_id);
			break;
		case tc::FileUploadTask::EFileUploadState::kPacketLoss:
			resp_upload->set_error_cause(tc::FileTransRespUpload::kPacketLoss);
			YK_LOGI("[Android-Upload][{}] RESP state=kPacketLoss", task_id);
			break;
		case tc::FileUploadTask::EFileUploadState::kSuccess:
			resp_upload->set_res(true);
			YK_LOGI("[Android-Upload][{}] RESP state=kSuccess", task_id);
			break;
		default:
			resp_upload->set_error_cause(tc::FileTransRespUpload::kUnknow);
			YK_LOGI("[Android-Upload][{}] RESP state=unknown({})", task_id, static_cast<int>(state));
			break;
		}
		upload_resp_func_(stream_id, resp_upload);
	}

	// 有异常的时候才会调用call_download_callback， 没有异常的话 直接发送下载数据包了
	void FileTransmitImpl::call_download_callback(const std::string& device_id, const std::string& stream_id, const std::string& task_id, FileDownloadTask::EFileDownloadState state) {
		// BUG-6 修复：download_except_func_ 是裸 std::function，注册前触发会抛 std::bad_function_call。
		// 与 call_upload_callback 的判空保持一致。
		if (!download_except_func_) {
			YK_LOGE("FileTransmitImpl download_except_func_ is null.");
			return;
		}
		auto resp_download = new tc::FileTransRespDownload();
		resp_download->set_task_id(task_id);
		resp_download->set_res(false);
		switch (state)
		{
		case tc::FileDownloadTask::EFileDownloadState::kNoExists:
			resp_download->set_error_cause(tc::FileTransRespDownload::kNoExists);
			break;
        case tc::FileDownloadTask::EFileDownloadState::kFailedRead:
            resp_download->set_error_cause(tc::FileTransRespDownload::kFailedRead);
            break;
        case tc::FileDownloadTask::EFileDownloadState::kFailedOpen:
			resp_download->set_error_cause(tc::FileTransRespDownload::kFailedOpen);
			break;
		default:
			resp_download->set_error_cause(tc::FileTransRespDownload::kUnknow);
			break;
		}
		download_except_func_(task_id, device_id, stream_id, resp_download);
	}

bool FileTransmitImpl::RegisterDownload(const std::string& id) {
    std::lock_guard lock(grant_token_mutex_);
    return connection_active_ && !id.empty() && downloads_.try_emplace(id).second;
}

void FileTransmitImpl::HandleDownload(const std::string& device_id, const std::string& stream_id,
                                      const std::string& source, const std::string& target, const std::string& id) {
    using State = FileDownloadTask::EFileDownloadState;
    auto cleanup = std::shared_ptr<void>(nullptr, [this, &id](void *) {
        std::lock_guard lock(grant_token_mutex_);
        downloads_.erase(id);
    });
    const auto active = [&] { // requires grant_token_mutex_
        const auto it = downloads_.find(id);
        return connection_active_ && it != downloads_.end() && !it->second.cancelled;
    };
    {
        std::lock_guard lock(grant_token_mutex_);
        if (!active()) return;
        auto &window = downloads_.at(id);
        window.stream = stream_id;
        // The receiver is already waiting while stat/open run on the phone.
        window.readingSince = std::chrono::steady_clock::now();
    }
    const auto fail = [&](State state) {
        {
            std::lock_guard lock(grant_token_mutex_);
            if (!active()) return;
        }
        call_download_callback(device_id, stream_id, id, state);
    };
    try {
        std::error_code ec;
        const auto size = std::filesystem::file_size(source, ec);
        if (ec) return fail(State::kNoExists);
        std::unique_ptr<FILE, decltype(&fclose)> input(fopen(source.c_str(), "rb"), &fclose);
        if (!input) return fail(State::kFailedOpen);
        ResetTokenBucket();
        const int timer = AddTimer(std::chrono::milliseconds(100), [this] { GrantTokenBucket(); });
        auto stop = std::shared_ptr<void>(nullptr, [this, timer](void *) { StopTimer(timer); });
        if (download_begin_func_) download_begin_func_(id, device_id, stream_id, source);
        std::vector<char> bytes(kSingleBufferSize);
        uint64_t sent = 0;
        for (uint64_t index = 0;; ++index) {
            const auto queued = std::chrono::steady_clock::now();
            {
                std::unique_lock lock(grant_token_mutex_);
                if (!active()) return;
                if (index == 0) downloads_.at(id).readingSince = {};
                const auto canSend = [&] {
                    auto it = downloads_.find(id);
                    return !connection_active_ || it == downloads_.end() || it->second.cancelled
                        || (token_bucket_ > 0 && index - it->second.acknowledged < kFileWindowPackets);
                };
                bool ready = canSend();
                while (!ready && active()) {
                    const auto limit = downloads_.at(id).deadline(queued);
                    if (std::chrono::steady_clock::now() >= limit) break;
                    ready = grant_token_cv_.wait_until(lock, limit, canSend);
                }
                if (!active()) return;
                if (ready) downloads_.at(id).readingSince = std::chrono::steady_clock::now();
                const auto elapsed = std::chrono::steady_clock::now() - queued;
                if (!ready || elapsed >= std::chrono::milliseconds(500)) {
                    const auto outstanding = index - downloads_.at(id).acknowledged;
                    const auto tokens = token_bucket_.load();
                    lock.unlock();
                    YK_LOGW("[Download] wait={}ms outstanding={} tokens={} timeout={}",
                            std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count(),
                            outstanding, tokens, !ready);
                }
                if (!ready) {
                    return fail(State::kUnknownError);
                }
            }
            const auto readStarted = std::chrono::steady_clock::now();
            const auto length = fread(bytes.data(), 1, bytes.size(), input.get());
            const auto readTime = std::chrono::steady_clock::now() - readStarted;
            if (readTime >= std::chrono::milliseconds(500)) {
                YK_LOGW("[Download] packet={} read={}ms", index,
                        std::chrono::duration_cast<std::chrono::milliseconds>(readTime).count());
            }
            if (ferror(input.get()) || length > size - sent || (!length && sent != size))
                return fail(State::kFailedRead);
            sent += length;
            const bool last = sent == size;
            if (last && (std::filesystem::file_size(source, ec) != size || ec)) return fail(State::kFailedRead);
            auto msg = std::make_shared<Message>();
            msg->set_type(kFileTransDataPacket);
            auto *packet = msg->mutable_file_trans_data_packet();
            packet->set_index(index);
            packet->set_transmit_direction(FileTransDataPacket::kDownload);
            packet->set_task_id(id);
            packet->set_src_file_path(source);
            packet->set_target_file_path(target);
            packet->set_file_size(size);
            packet->set_data(bytes.data(), length);
            packet->set_transmit_state(last ? FileTransDataPacket::kEnd : FileTransDataPacket::kTransmitting);
            {
                std::lock_guard lock(grant_token_mutex_);
                const auto it = downloads_.find(id);
                if (!connection_active_ || it == downloads_.end() || it->second.cancelled) return;
                it->second.readingSince = {};
                it->second.submitted = index + 1;
            }
            if (!send_data_packet_func_ || !send_data_packet_func_(stream_id, msg)) return fail(State::kUnknownError);
            TryConsumeToken();
            if (last) {
                if (download_end_func_) download_end_func_(id, device_id, stream_id, source);
                break;
            }
        }
    } catch (const std::exception&) {
        fail(State::kUnknownError);
    }
}

void FileTransmitImpl::HandleSaveFileException(const std::string&, FileTransSaveFileException exception) {
    HandleCancelTransmit(exception.task_id(), true);
}

void FileTransmitImpl::HandleCancelTransmit(const std::string& task_id, bool is_download) {
    if (is_download) {
        std::lock_guard lock(grant_token_mutex_);
        if (auto it = downloads_.find(task_id); it != downloads_.end()) it->second.cancelled = true;
        grant_token_cv_.notify_all();
    } else {
        std::lock_guard lock(id_with_upload_task_mutex_);
        finished_uploads_[task_id] = std::chrono::steady_clock::now();
        id_with_upload_task_.erase(task_id);
        std::lock_guard progress(write_mutex_);
        cancelled_uploads_.erase(task_id);
    }
}

void FileTransmitImpl::OnConnectionLost() {
    // This object belongs to a single authenticated connection. Never revive
    // old queued work when a later connection creates a new transfer plugin.
    connection_active_.store(false);
    {
        std::lock_guard lock(id_with_upload_task_mutex_);
        id_with_upload_task_.clear();
    }
    std::lock_guard lock(grant_token_mutex_);
    downloads_.clear();
    grant_token_cv_.notify_all();
}

void FileTransmitImpl::HandleFileTransDataPacketResponse(const FileTransDataPacketResponse& response,
                                                       const std::string& notice, const std::string& stream) {
    if (notice == kReadPending) {
        // Never block the transport behind an upload worker in fsync. Such
        // a worker is not eligible for expiry, and active readers repeat.
        std::unique_lock lock(id_with_upload_task_mutex_, std::try_to_lock);
        if (!lock || !connection_active_) return;
        const auto it = id_with_upload_task_.find(response.task_id());
        if (it != id_with_upload_task_.end() && it->second->stream_id_ == stream &&
            it->second->next_index_ == response.index())
            it->second->source_reading_at_ = std::chrono::steady_clock::now();
        return;
    }
    if (!notice.empty() && notice != kWritePending) return;
    std::lock_guard lock(grant_token_mutex_);
    auto it = downloads_.find(response.task_id());
    if (it == downloads_.end()) return;
    auto &window = it->second;
    if (response.index() >= window.submitted || response.index() < window.acknowledged) return;
    if (notice == kWritePending) {
        if (response.index() + 1 < window.pending) return;
        window.pending = response.index() + 1;
        window.pendingAt = std::chrono::steady_clock::now();
        return;
    }
    window.acknowledged = response.index() + 1;
    window.acknowledgedAt = std::chrono::steady_clock::now();
    grant_token_cv_.notify_all();
}

    void FileTransmitImpl::GrantTokenBucket() {
		// BUG-3 修复（与 PC 侧对称）：floor 保底 +1 治低速饥饿；fetch_add 治并发 -- 丢更新；CAS 封顶防无限累积。
		int64_t grant = static_cast<int64_t>(speed_by_MB_per_100ms_ / kSingleBufferSize);
		if (grant < 1) {
			grant = 1;
		}
		token_bucket_.fetch_add(grant);
		int64_t cur = token_bucket_.load();
		while (cur > kTokenBucketCap) {
			if (token_bucket_.compare_exchange_weak(cur, kTokenBucketCap)) {
				break;
			}
		}
		std::unique_lock<std::mutex> lck{ grant_token_mutex_ };
		grant_token_cv_.notify_all();
	}

	void FileTransmitImpl::ResetTokenBucket() {
		token_bucket_ = 10;
	}

	bool FileTransmitImpl::TryConsumeToken() {
		// BUG-3 修复：仅当 token>0 时 CAS 递减，避免超时退出后仍 -- 致令牌桶走负。
		int64_t expected = token_bucket_.load();
		while (expected > 0) {
			if (token_bucket_.compare_exchange_weak(expected, expected - 1)) {
				return true;
			}
		}
		return false;
	}

	void FileTransmitImpl::SetMaxSpeedBybitPerSecond(uint64_t speed) {
		if (0 == speed) {
			// BUG-12 修复：0 语义=不限速，而非无效输入。令牌补充量置上限，等效无节流。
			speed_by_bit_per_1000ms_ = 0;
			speed_by_MB_per_100ms_ = kMaxSpeedByMBPer100ms;

			return;
		}
		speed_by_bit_per_1000ms_ = speed;
		speed_by_MB_per_100ms_ = speed_by_bit_per_1000ms_ * 0.1 * 0.1 * 0.85;
		if (speed_by_MB_per_100ms_ > kMaxSpeedByMBPer100ms) {
			speed_by_MB_per_100ms_ = kMaxSpeedByMBPer100ms;
		}

	}

	uint64_t FileTransmitImpl::GetMaxSpeedBybitPerSecond() {
		return speed_by_bit_per_1000ms_;
	}
}
