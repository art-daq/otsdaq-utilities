#include "otsdaq-utilities/Console/OtsKafkaReader.h"
#include "otsdaq/Macros/CoutMacros.h"
#include "otsdaq/Macros/StringMacros.h"
#include "otsdaq/MessageFacility/MessageFacility.h"

#ifdef OTS_HAVE_RDKAFKA
#include <librdkafka/rdkafka.h>
#include <nlohmann/json.hpp>
#endif

#include <unistd.h>  //for gethostname, getpid
#include <algorithm>
#include <cctype>  //for tolower
#include <cstdio>  //for snprintf
#include <sstream>

using namespace ots;

#undef __MF_SUBJECT__
#define __MF_SUBJECT__ "OtsKafkaReader"

// The reading thread, the status fields and the JSON helpers follow the KafkaAlarmReader
//	of the Slow Controls Dashboard (otsdaq-utilities/SlowControlsDashboard/KafkaAlarmReader.cc),
//	written by Antonio Gioiosa.

const size_t OtsKafkaReader::MAX_RECORDS_PER_TOPIC = 2000;
const size_t OtsKafkaReader::MAX_RECORD_SIZE       = 100000;

namespace
{
//==============================================================================
/// returns str ready to be placed inside a JSON string
std::string escapeJSON(const std::string& str)
{
	std::string retStr;
	retStr.reserve(str.size() + 20);
	char hex[8];
	for(const unsigned char c : str)
	{
		switch(c)
		{
		case '\n':
			retStr += "\\n";
			break;
		case '"':
			retStr += "\\\"";
			break;
		case '\t':
			retStr += "\\t";
			break;
		case '\r':
			retStr += "\\r";
			break;
		case '\\':
			retStr += "\\\\";
			break;
		default:
			if(c < 0x20 || c == 0x7f)
			{
				snprintf(hex, sizeof(hex), "\\u%04x", c);
				retStr += hex;
			}
			else
				retStr += (char)c;
		}
	}
	return retStr;
}  // end escapeJSON()

//==============================================================================
std::string toLower(std::string str)
{
	std::transform(str.begin(), str.end(), str.begin(), [](unsigned char c) {
		return std::tolower(c);
	});
	return str;
}  // end toLower()

#ifdef OTS_HAVE_RDKAFKA
//==============================================================================
/// log callback, to keep librdkafka from printing to stderr at every reconnect attempt
void logCallback(const rd_kafka_t* /*rk*/,
                 int /*level*/,
                 const char* /*fac*/,
                 const char* /*buf*/)
{
}  // end logCallback()

//==============================================================================
std::string getJSONString(const nlohmann::json& json, const char* field)
{
	auto it = json.find(field);
	if(it == json.end() || !it->is_string())
		return "";
	return it->get<std::string>();
}  // end getJSONString()
#endif
}  // namespace

//==============================================================================
OtsKafkaReader::OtsKafkaReader(void)
{
#ifndef OTS_HAVE_RDKAFKA
	disabledReason_ = "librdkafka was not found at compile time.";
#else
	disabledReason_ = "No Kafka brokers are configured. To configure them, add the "
	                  "KafkaPublisherTable with an enabled record to the Context group.";
#endif
}  // end constructor()

//==============================================================================
OtsKafkaReader::~OtsKafkaReader(void)
{
	exitThread_ = true;
	if(thread_.joinable())
		thread_.join();
}  // end destructor()

//==============================================================================
/// start
///	Starts the reading thread on first call with brokers (i.e., there is no connection
/// 	to Kafka until the first user request). Later calls do nothing: the brokers and
/// 	topics are fixed until the supervisor is restarted.
void OtsKafkaReader::start(const std::string&              brokers,
                           const std::vector<TopicInfo_t>& topics)
{
#ifdef OTS_HAVE_RDKAFKA
	if(brokers == "" || topics.empty())
		return;
	if(threadStarted_.exchange(true))
		return;

	{
		std::lock_guard<std::mutex> lock(mutex_);
		brokers_ = brokers;
		for(const auto& topic : topics)
		{
			if(topic.name == "" || topics_.find(topic.name) != topics_.end())
				continue;
			topicNames_.push_back(topic.name);
			topics_[topic.name].label = topic.label != "" ? topic.label : topic.name;
		}
		enabled_        = true;
		disabledReason_ = "";
	}

	__COUT_INFO__ << "Starting to read ots topics {"
	              << StringMacros::vectorToString(topicNames_) << "} from Kafka at "
	              << brokers << __E__;
	thread_ = std::thread([this]() { readLoop(); });
#else
	(void)brokers;
	(void)topics;
#endif
}  // end start()

//==============================================================================
/// readLoop
///	Thread that reads the last MAX_RECORDS_PER_TOPIC records of each topic, and then
/// 	follows the new records.
void OtsKafkaReader::readLoop(void)
{
#ifdef OTS_HAVE_RDKAFKA
	char hostname[256] = "";
	gethostname(hostname, sizeof(hostname) - 1);
	const std::string clientId =
	    "ots-kafka-viewer-" + std::string(hostname) + "-" + std::to_string(getpid());

	char             errstr[512];
	rd_kafka_conf_t* conf = rd_kafka_conf_new();

	std::vector<std::pair<std::string, std::string>> settings(
	    {{"bootstrap.servers", brokers_},
	     {"client.id", clientId},
	     //Note: group.id is required by librdkafka, but since partitions are assigned
	     //	explicitly and nothing is committed, no group is ever created at the broker
	     {"group.id", clientId},
	     {"enable.auto.commit", "false"},
	     {"enable.auto.offset.store", "false"},
	     {"enable.partition.eof", "true"},
	     {"auto.offset.reset", "earliest"},
	     {"socket.keepalive.enable", "true"}});
	for(const auto& setting : settings)
		if(rd_kafka_conf_set(conf,
		                     setting.first.c_str(),
		                     setting.second.c_str(),
		                     errstr,
		                     sizeof(errstr)) != RD_KAFKA_CONF_OK)
		{
			__COUT_WARN__ << "Kafka reading failed, illegal " << setting.first << " = '"
			              << setting.second << "': " << errstr << __E__;
			rd_kafka_conf_destroy(conf);
			std::lock_guard<std::mutex> lock(mutex_);
			lastKafkaError_     = errstr;
			lastKafkaErrorTime_ = time(0);
			return;
		}
	rd_kafka_conf_set_log_cb(conf, logCallback);

	rd_kafka_t* consumer = rd_kafka_new(RD_KAFKA_CONSUMER, conf, errstr, sizeof(errstr));
	if(!consumer)
	{
		__COUT_WARN__ << "Kafka reading failed, the consumer could not be created: "
		              << errstr << __E__;
		rd_kafka_conf_destroy(conf);  //conf is only owned by consumer on success
		std::lock_guard<std::mutex> lock(mutex_);
		lastKafkaError_     = errstr;
		lastKafkaErrorTime_ = time(0);
		return;
	}
	rd_kafka_poll_set_consumer(consumer);

	//Note: the ots topics have a single partition
	rd_kafka_topic_partition_list_t* partitions =
	    rd_kafka_topic_partition_list_new(topicNames_.size());
	for(const auto& topic : topicNames_)
		rd_kafka_topic_partition_list_add(partitions, topic.c_str(), 0)->offset =
		    RD_KAFKA_OFFSET_TAIL(MAX_RECORDS_PER_TOPIC);
	rd_kafka_resp_err_t err = rd_kafka_assign(consumer, partitions);
	rd_kafka_topic_partition_list_destroy(partitions);
	if(err)
	{
		__COUT_WARN__ << "Kafka reading failed at topic assignment: "
		              << rd_kafka_err2str(err) << __E__;
		std::lock_guard<std::mutex> lock(mutex_);
		lastKafkaError_     = rd_kafka_err2str(err);
		lastKafkaErrorTime_ = time(0);
	}

	while(!err && !exitThread_)
	{
		rd_kafka_message_t* message =
		    rd_kafka_consumer_poll(consumer, 500 /*timeout_ms*/);
		if(!message)
			continue;

		const std::string topic = message->rkt ? rd_kafka_topic_name(message->rkt) : "";

		if(message->err == RD_KAFKA_RESP_ERR__PARTITION_EOF)
		{
			std::lock_guard<std::mutex> lock(mutex_);
			auto                        it = topics_.find(topic);
			if(it != topics_.end())
			{
				it->second.loaded = true;
				it->second.error  = "";
			}
		}
		else if(message->err)
		{
			std::lock_guard<std::mutex> lock(mutex_);
			auto                        it = topics_.find(topic);
			if(it != topics_.end())  //e.g. the topic does not exist (yet) at the broker
			{
				it->second.error     = rd_kafka_message_errstr(message);
				it->second.errorTime = time(0);
			}
			else
			{
				lastKafkaError_     = rd_kafka_message_errstr(message);
				lastKafkaErrorTime_ = time(0);
			}
		}
		else
		{
			rd_kafka_timestamp_type_t timestampType;
			const int64_t timestamp = rd_kafka_message_timestamp(message, &timestampType);
			handleMessage(
			    topic,
			    std::string((const char*)message->key, message->key_len),
			    (const char*)message->payload,
			    message->len,
			    timestampType == RD_KAFKA_TIMESTAMP_NOT_AVAILABLE ? 0 : timestamp / 1000,
			    message->offset);
		}
		rd_kafka_message_destroy(message);
	}  //end primary read loop

	rd_kafka_consumer_close(consumer);
	rd_kafka_destroy(consumer);
#endif
}  // end readLoop()

//==============================================================================
/// handleMessage
///	Adds one Kafka record to the cache of its topic.
///	Only valid JSON objects are kept as is, since records are forwarded to the web as
/// 	is. Anything else (e.g. a writer that does not follow the record format) is kept
/// 	as a record of type "invalid", with the start of the text as message.
void OtsKafkaReader::handleMessage(const std::string& topic,
                                   const std::string& key,
                                   const char*        payload,
                                   size_t             payloadSize,
                                   time_t             kafkaTime,
                                   int64_t            offset)
{
#ifdef OTS_HAVE_RDKAFKA
	Record_t record;
	record.offset    = offset;
	record.kafkaTime = kafkaTime;
	record.key       = key;

	nlohmann::json json;
	if(payload && payloadSize && payloadSize <= MAX_RECORD_SIZE)
		json = nlohmann::json::parse(
		    payload, payload + payloadSize, nullptr, false /*allow_exceptions*/);

	if(json.is_object())
	{
		record.subsystem = getJSONString(json, "subsystem");
		record.area      = getJSONString(json, "area");
		//invalid UTF-8 is replaced, so that dump never throws
		record.record =
		    json.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
	}
	else
	{
		const size_t   maxTextSize = 2000;
		nlohmann::json invalid;
		invalid["type"]    = "invalid";
		invalid["message"] = (payload && payloadSize)
		                         ? std::string(payload, std::min(payloadSize, maxTextSize))
		                         : std::string();
		invalid["invalidReason"] =
		    (!payload || !payloadSize)
		        ? "The record is empty."
		        : (payloadSize > MAX_RECORD_SIZE
		               ? "The record size of " + std::to_string(payloadSize) +
		                     " bytes is above the limit."
		               : "The record is not a JSON object.");
		record.record =
		    invalid.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
	}

	std::lock_guard<std::mutex> lock(mutex_);
	auto                        it = topics_.find(topic);
	if(it == topics_.end())
		return;
	Topic_t& topicStruct = it->second;
	++topicStruct.messageCount;
	topicStruct.lastOffset = offset;
	topicStruct.error      = "";
	topicStruct.records.push_back(std::move(record));
	while(topicStruct.records.size() > MAX_RECORDS_PER_TOPIC)
		topicStruct.records.pop_front();
#else
	(void)topic;
	(void)key;
	(void)payload;
	(void)payloadSize;
	(void)kafkaTime;
	(void)offset;
#endif
}  // end handleMessage()

//==============================================================================
/// getRecordsJSON
///	Returns the status, the summary of every topic (for the tabs of the page), and the
/// 	most recent records of the topic given that match the filters, newest first.
std::string OtsKafkaReader::getRecordsJSON(const std::string& topic,
                                           const std::string& textFilter,
                                           const std::string& subsystemFilter,
                                           const std::string& areaFilter,
                                           size_t             maxRows)
{
	const std::string filter = toLower(textFilter);

	std::lock_guard<std::mutex> lock(mutex_);

	std::string json = "{";
	json += "\"enabled\":" + std::string(enabled_ ? "true" : "false") + ",";
	json += "\"disabledReason\":\"" + escapeJSON(disabledReason_) + "\",";
	json += "\"brokers\":\"" + escapeJSON(brokers_) + "\",";
	json += "\"serverTime\":" + std::to_string(time(0)) + ",";
	json += "\"lastKafkaError\":\"" + escapeJSON(lastKafkaError_) + "\",";
	json += "\"lastKafkaErrorTime\":" + std::to_string(lastKafkaErrorTime_) + ",";

	json += "\"topics\":[";
	bool first = true;
	for(const auto& topicName : topicNames_)
	{
		const Topic_t& topicStruct = topics_.at(topicName);
		json += std::string(first ? "" : ",") + "{\"name\":\"" + escapeJSON(topicName) +
		        "\",\"label\":\"" + escapeJSON(topicStruct.label) +
		        "\",\"loaded\":" + (topicStruct.loaded ? "true" : "false") +
		        ",\"cachedCount\":" + std::to_string(topicStruct.records.size()) +
		        ",\"lastOffset\":" + std::to_string(topicStruct.lastOffset) +
		        ",\"error\":\"" + escapeJSON(topicStruct.error) +
		        "\",\"errorTime\":" + std::to_string(topicStruct.errorTime) + "}";
		first = false;
	}
	json += "],";

	json += "\"topic\":\"" + escapeJSON(topic) + "\",";
	json += "\"records\":[";
	size_t count = 0, matchedCount = 0;
	auto   topicIt = topics_.find(topic);
	if(topicIt != topics_.end())
		for(auto it = topicIt->second.records.rbegin();
		    it != topicIt->second.records.rend();
		    ++it)
		{
			if(subsystemFilter != "" && it->subsystem != subsystemFilter)
				continue;
			if(areaFilter != "" && it->area != areaFilter)
				continue;
			if(filter != "" && toLower(it->record).find(filter) == std::string::npos)
				continue;
			++matchedCount;
			if(count >= maxRows)
				continue;  //keep counting the matches
			json += std::string(count ? "," : "") +
			        "{\"offset\":" + std::to_string(it->offset) +
			        ",\"kafkaTime\":" + std::to_string(it->kafkaTime) + ",\"key\":\"" +
			        escapeJSON(it->key) + "\",\"record\":" + it->record + "}";
			++count;
		}
	json += "],";
	json += "\"matchedCount\":" + std::to_string(matchedCount) + "}";
	return json;
}  // end getRecordsJSON()
