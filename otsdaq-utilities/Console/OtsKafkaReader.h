#ifndef _ots_OtsKafkaReader_h_
#define _ots_OtsKafkaReader_h_

#include <atomic>
#include <ctime>
#include <deque>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace ots
{

// clang-format off

////// class define
/// OtsKafkaReader
///	This class reads the most recent records of the ots Kafka topics, for the Kafka
/// 	Viewer page (KafkaViewer.html) served by the Console Supervisor. It is a read-only
/// 	consumer: nothing is ever written to Kafka, and no consumer group offsets are committed.
///
///	The reading follows the KafkaAlarmReader of the Slow Controls Dashboard, written by
/// 	Antonio Gioiosa for the Alarms page (KafkaAlarms.html): one thread, explicit
/// 	partition assignment, and a cache of records that the web requests are served from.
///
///	The topics are the ones written by the OtsKafkaPublisher and by the Kafka
/// 	MessageFacility destination (see otsdaq/MessageFacility/OtsKafkaPublisher.h):
///		OtsError, OtsActions, OtsSystemMessages, OtsConsole
/// 	plus any other topic that follows the same record format, e.g. the findings
/// 	published by AI agents. Such a record is a JSON object with (at least) the fields:
///		{"v":1, "time":<seconds since 1970>, "type":"...", "source":"...", "message":"..."}
/// 	and the instance fields "subsystem" and "area", to say which ots it is about.
/// 	Records that are not a JSON object are still shown, marked as invalid.
///
///	Note: only partition 0 of each topic is read (the ots topics have a single partition).
class OtsKafkaReader
{
  public:
	struct TopicInfo_t
	{
		std::string 				name, label;
	}; //end TopicInfo_t struct

									OtsKafkaReader						(void);
									~OtsKafkaReader						(void);

	/// starts the reading thread, if not already started (i.e., there is no connection to Kafka until the first user request)
	void 							start								(const std::string& brokers, const std::vector<TopicInfo_t>& topics);

	/// returns JSON object with the summary of all topics and the (filtered) most recent records of one topic, newest first
	///	subsystemFilter and areaFilter: if not empty, only records with that value of the instance field are returned
	std::string						getRecordsJSON						(const std::string& topic, const std::string& textFilter,
																		 const std::string& subsystemFilter, const std::string& areaFilter, size_t maxRows);

	static const size_t 			MAX_RECORDS_PER_TOPIC, MAX_RECORD_SIZE;

  private:
	struct Record_t
	{
		int64_t 					offset    = 0;
		time_t 						kafkaTime = 0;
		std::string 				key, record /*JSON object*/, subsystem, area;
	}; //end Record_t struct

	struct Topic_t
	{
		std::string 				label;
		std::deque<Record_t>		records;
		bool 						loaded       = false; ///< true once the end of the topic was reached
		size_t 						messageCount = 0;
		int64_t 					lastOffset   = -1;
		std::string 				error; ///< e.g. the topic does not exist at the broker
		time_t 						errorTime    = 0;
	}; //end Topic_t struct

	void 							readLoop							(void);
	void 							handleMessage						(const std::string& topic, const std::string& key,
																		 const char* payload, size_t payloadSize, time_t kafkaTime, int64_t offset);

	bool							enabled_ = false;
	std::string 					brokers_, disabledReason_;
	std::vector<std::string>		topicNames_; ///< in display order

	std::mutex						mutex_; ///< protects everything below
	std::map<std::string /*topic*/, Topic_t>
									topics_;
	std::string						lastKafkaError_;
	time_t							lastKafkaErrorTime_ = 0;

	std::thread						thread_;
	std::atomic<bool>				threadStarted_{false}, exitThread_{false};
};

// clang-format on
}  // namespace ots

#endif
