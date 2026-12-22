#include "otsdaq-utilities/SlowControlsDashboard/SlowControlsDashboardSupervisor.h"
#include <dirent.h>    //for DIR
#include <sys/stat.h>  //for stat() quickly checking if file exists
#include <fstream>
#include <sstream>
#include <thread>  //for std::thread

#include <functional>
#include <regex>
#include "otsdaq/SlowControlsCore/MakeSlowControls.h"
#include "otsdaq/SlowControlsCore/SlowControlsVInterface.h"

using namespace ots;

#define CONTROLS_SUPERVISOR_DATA_PATH \
	std::string(__ENV__("SERVICE_DATA_PATH")) + "/ControlsDashboardData/"
#define PAGES_DIRECTORY CONTROLS_SUPERVISOR_DATA_PATH + "pages/"
#define PAGES_PUBLIC_DIRECTORY CONTROLS_SUPERVISOR_DATA_PATH + "pages/public/"
#define PAGES_PRIVATE_DIRECTORY CONTROLS_SUPERVISOR_DATA_PATH + "pages/private/"
// the channel command rules are with the masks of the views of the user web pages,
//	one optional file for each view: <USER_WEB_PATH>/masks/<view>/channelCommandRules.txt
#define CHANNEL_COMMAND_RULES_DIRECTORY std::string(__ENV__("USER_WEB_PATH")) + "/masks/"
#define CHANNEL_COMMAND_RULES_FILE_NAME "channelCommandRules.txt"

XDAQ_INSTANTIATOR_IMPL(SlowControlsDashboardSupervisor)

//==============================================================================
SlowControlsDashboardSupervisor::SlowControlsDashboardSupervisor(
    xdaq::ApplicationStub* stub)
    : CoreSupervisorBase(stub), alarms_(), alarms_timestamp_()
{
	__SUP_COUT__ << "Constructor." << __E__;

	INIT_MF("." /*directory used is USER_DATA/LOG/.*/);

	// make controls dashboard supervisor directories in case they don't exist
	mkdir(((std::string)(CONTROLS_SUPERVISOR_DATA_PATH)).c_str(), 0755);
	mkdir(((std::string)(PAGES_DIRECTORY)).c_str(), 0755);
	mkdir(((std::string)(PAGES_PUBLIC_DIRECTORY)).c_str(), 0755);
	mkdir(((std::string)(PAGES_PRIVATE_DIRECTORY)).c_str(), 0755);

	interface_              = NULL;
	alarmNotifyRefreshRate_ = 60;  // seconds

	init();

	__SUP_COUT__ << "Constructed." << __E__;
}  // end constructor

//==============================================================================
SlowControlsDashboardSupervisor::~SlowControlsDashboardSupervisor(void)
{
	__SUP_COUT__ << "Destructor." << __E__;
	destroy();
	__SUP_COUT__ << "Destructed." << __E__;
}  // end destructor()

//==============================================================================
void SlowControlsDashboardSupervisor::destroy(void)
{
	// called by destructor
	delete interface_;
}  // end destroy()

//==============================================================================
void SlowControlsDashboardSupervisor::init(void)
/// called by constructor
{
	UID_ = 0;

	__SUP_COUT__ << __E__;
	ConfigurationTree node = CorePropertySupervisorBase::getSupervisorTableNode();
	std::string       pluginType;

	try
	{
		pluginType =
		    node.getNode("SlowControlsInterfacePluginType").getValue<std::string>();
	}
	catch(...)
	{
		// failed to get plugin type through supervisor table link, so try app property
		__SUP_COUT__ << "Pluging type was not definded through supervisor table, trying "
		                "supervisor property..."
		             << __E__;
		pluginType = CorePropertySupervisorBase::getSupervisorProperty(
		    "ControlsInterfacePluginType");
	}

	try
	{
		alarmNotifyRefreshRate_ = node.getNode("AlarmCheckRefreshPeriod").getValue<int>();
		__SUP_COUTV__(alarmNotifyRefreshRate_);
	}
	catch(...)
	{
		__COUT_WARN__ << "Couldn't find `AlarmCheckRefreshPeriod`. Default "
		                 "alarmNotifyRefreshRate = "
		              << alarmNotifyRefreshRate_ << " seconds." << __E__;
	}

	__COUTV__(pluginType);

	try
	{
		interface_ = makeSlowControls(
		    pluginType,
		    CorePropertySupervisorBase::getSupervisorUID(),
		    CorePropertySupervisorBase::getContextTreeNode(),
		    CorePropertySupervisorBase::getSupervisorConfigurationPath());
	}
	catch(...)
	{
	}

	if(interface_ == nullptr)
	{
		__SS__ << "Slow Control interface plugin construction failed of type "
		       << pluginType << __E__;
		__SS_THROW__;
	}

	interface_->setNewAlarmCallback(
	    std::bind(&SlowControlsDashboardSupervisor::handleNewAlarms, this));

	//
	// interface_->initialize();
	std::thread(
	    [](SlowControlsDashboardSupervisor* cs) {
		    // lockout the messages array for the remainder of the scope
		    // this guarantees the reading thread can safely access the messages
		    std::lock_guard<std::mutex> lock(cs->pluginBusyMutex_);

		    cs->interface_->initialize();
	    },
	    this)
	    .detach();  // thread completes after creating, subscribing, and getting
	//	                // parameters for all channels

	//
	// checkSubscription
	std::thread(
	    [](SlowControlsDashboardSupervisor* cs) {
		    // lockout the messages array for the remainder of the scope
		    // this guarantees the reading thread can safely access the messages
		    // std::lock_guard<std::mutex> lock(cs->pluginBusyMutex_);
		    // cs->checkSubscriptions(cs);
		    cs->checkSlowControlsAlarms(cs);
	    },
	    this)
	    .detach();  // thread check EPICS slow controls alarms

	__SUP_COUT__ << "Finished init() w/ interface: " << pluginType << __E__;

	// add interface plugin to state machine list
	CoreSupervisorBase::theStateMachineImplementation_.push_back(interface_);
}  //end init()

//==============================================================================
void SlowControlsDashboardSupervisor::handleNewAlarms()
{ __COUT__ << "DEBUG handleNewAlarms" << __E__; }  //end handleNewAlarms()

//==============================================================================
/// Manage channel subscriptions to Interface
void SlowControlsDashboardSupervisor::checkSlowControlsAlarms(
    SlowControlsDashboardSupervisor* cs)
{
	{  //create mutex scope
		std::lock_guard<std::mutex> lock(cs->alarmCheckThreadErrorMutex_);
		cs->alarmCheckThreadError_ = "";
	}

	while(true)
	{
		alarms_ =
		    cs->interface_
		        ->checkAlarmNotifications();  // note: this calls is potential expensive since it probes the interface every time
		alarms_timestamp_ = std::chrono::system_clock::now();
		if(alarms_.size())
			__COUT__ << "checkSlowControlsAlarms() found count = " << alarms_.size()
			         << __E__;

		try
		{
			for(const auto& alarm : alarms_)
			{
				if(alarm.size() > 8)
				{
					time_t      rawtime = static_cast<time_t>(std::stoi(alarm[1]));
					char*       dt      = ctime(&rawtime);
					std::string subject = "Slow Control Alarm Notification";
					std::string message = "PV: " + alarm[0] + "\n" + " at time: " + dt +
					                      "\n" + " value: " + alarm[2] + "" +
					                      " status: " + alarm[3] + "" +
					                      " severity: " + alarm[4];

					__COUTT__ << "checkSlowControlsAlarms() subject '" << subject
					          << "' message '" << message << "' alarm name '" << alarm[5]
					          << "' notify to '" << alarm[8] << "' at '" << alarm[6]
					          << "' send mail " << alarm[7] << __E__;

					// toList can be "*", or "Tracker:10", "Ryan, Antonio"
					// theRemoteWebUsers_.sendSystemMessage(
					//    "*" /*toList*/, "Subject", "Message", false /*doEmail*/);
					theRemoteWebUsers_.sendSystemMessage(
					    alarm[6], subject, message, alarm[7] == "Yes" ? true : false);
				}
			}
		}
		catch(const std::runtime_error& e)
		{
			__SS__ << e.what() << '\n';
			std::lock_guard<std::mutex> lock(cs->alarmCheckThreadErrorMutex_);
			cs->alarmCheckThreadError_ = ss.str();
			__COUT_ERR__ << ss.str();
		}
		catch(const std::exception& e)
		{
			__SS__ << e.what() << '\n';
			std::lock_guard<std::mutex> lock(cs->alarmCheckThreadErrorMutex_);
			cs->alarmCheckThreadError_ = ss.str();
			__COUT_ERR__ << ss.str();
		}
		catch(...)
		{
			__SS__ << "checkSlowControlsAlarms() ERROR While sendin alarm messages"
			       << __E__;
			try
			{
				throw;
			}  //one more try to printout extra info
			catch(const std::exception& e)
			{
				ss << "Exception message: " << e.what();
			}
			catch(...)
			{
			}
			std::lock_guard<std::mutex> lock(cs->alarmCheckThreadErrorMutex_);
			cs->alarmCheckThreadError_ = ss.str();
			__COUT_ERR__ << ss.str();
		}

		sleep(alarmNotifyRefreshRate_);
	}  //end primary loop
}  // end checkSlowControlsAlarms()

//==============================================================================
/// Manage channel subscriptions to Interface
void SlowControlsDashboardSupervisor::checkSubscriptions(
    SlowControlsDashboardSupervisor* cs)
{
	__COUT__ << "checkSubscriptions() initializing..." << __E__;
	std::vector<std::string> channelList;
	std::vector<int>         channelRefreshRates;
	while(true)
	{
		channelList         = {"FIRST VALUE"};
		channelRefreshRates = {};
		std::map<int, std::set<std::string>>::iterator mapReference =
		    cs->channelDependencyLookupMap_.begin();
		while(mapReference !=
		      cs->channelDependencyLookupMap_
		          .end())  // We have here current list of Channel Dependencies
		{
			for(auto channel : mapReference->second)
			{
				int refreshRate = 15;  // seconds
				channelRefreshRates.push_back(refreshRate);

				__COUT__ << "THREAD actual time: " << std::time(NULL)
				         << "; uidPollTimeMap + 10 * refreshTime: "
				         << cs->uidPollTimeMap_.at(mapReference->first) + 10 * refreshRate
				         << " seconds" << __E__;
				if(std::time(NULL) >
				   cs->uidPollTimeMap_.at(mapReference->first) + 10 * refreshRate)
				{
					try
					{
						cs->channelDependencyLookupMap_.erase(mapReference->first);
						continue;
					}
					catch(const std::exception& e)
					{
						continue;
					}
				}

				std::vector<std::string>::iterator it =
				    find(channelList.begin(), channelList.end(), channel);
				if(it == channelList.end())
				{
					// cs->interface_->unsubscribe(channel);
					// cs->interface_->subscribe(channel);
					channelList.push_back(channel);
					__COUT__ << "Channel: " << channel << " refreshRate:  " << refreshRate
					         << " seconds" << __E__;
					__COUT__ << "channelDependencyLookupMap_.size(): "
					         << cs->channelDependencyLookupMap_.size()
					         << " UID: " << mapReference->first
					         << " mapReference->second.size(): "
					         << mapReference->second.size() << __E__;
				}

				sleep(1);
			}
			mapReference++;
		}
		int minTime = 30;  // seconds
		if(channelRefreshRates.size() > 0)
			minTime =
			    *min_element(channelRefreshRates.begin(), channelRefreshRates.end());
		sleep(minTime);
		__COUT__ << "Loop over channels subscribing - waiting time: " << minTime
		         << " seconds" << __E__;
	}
}

//==============================================================================
/// setSupervisorPropertyDefaults
///		override to set defaults for supervisor property values (before user settings
/// override)
void SlowControlsDashboardSupervisor::setSupervisorPropertyDefaults()
{
	CorePropertySupervisorBase::setSupervisorProperty(
	    CorePropertySupervisorBase::SUPERVISOR_PROPERTIES.CheckUserLockRequestTypes, "*");

	// requests that a read-only user account may send (reads that change nothing)
	//	(same requests as allowed when the whole supervisor is ReadOnly, plus loadPage)
	CorePropertySupervisorBase::setSupervisorProperty(
	    CorePropertySupervisorBase::SUPERVISOR_PROPERTIES.ReadOnlyAllowedRequestTypes,
	    "get* | loadPage | loadPhoebusPage | generateUID | userActivityHeartbeat | poll "
	    "| uid"
	    " | isUserAdmin");

}  // end setSupervisorPropertyDefaults()

//==============================================================================
/// forceSupervisorPropertyValues
///		override to force supervisor property values (and ignore user settings)
void SlowControlsDashboardSupervisor::forceSupervisorPropertyValues()
{
	CorePropertySupervisorBase::setSupervisorProperty(
	    CorePropertySupervisorBase::SUPERVISOR_PROPERTIES.AutomatedRequestTypes,
	    "poll | getKafkaAlarms | getKafkaAlarmTree | getArchiveHistory | "
	    "getKafkaAlarmHistory | getArchiverStatus");

	if(CorePropertySupervisorBase::isReadOnly())
	{
		CorePropertySupervisorBase::
		    setSupervisorProperty(  // block users from writing if no write access
		        CorePropertySupervisorBase::SUPERVISOR_PROPERTIES
		            .UserPermissionsThreshold,
		        "*=0 | getPages=1 | loadPhoebusPage=1 | getList=1 | getPVSettings=1 | getPvArchiverData=1 | generateUID=1 | getUserPermissions=1 |\
			 userActivityHeartbeat=1 | poll=1 | uid=1 | isUserAdmin=1 | getLastAlarmsData=1 | getAlarmsLogData=1 | getAlarmsCheck=1 | getPvData=1 | getKafkaAlarms=1 | getKafkaAlarmTree=1 | getArchiveHistory=1 | getKafkaAlarmHistory=1 | getArchiverStatus=1 | getChannelCommandInfo=1 ");

		CorePropertySupervisorBase::
		    setSupervisorProperty(  // allow no login on certain requests (i.e. standAloneMode pages)
		        CorePropertySupervisorBase::SUPERVISOR_PROPERTIES
		            .AllowNoLoginRequestTypes,
		        "getPages | getList | loadPhoebusPage | generateUID | poll | "
		        "getPVSettings");
		__COUT_INFO__ << "readOnly true in setSupervisorProperty" << __E__;
	}
}  //end forceSupervisorPropertyValues()

//==============================================================================
void SlowControlsDashboardSupervisor::request(const std::string& requestType,
                                              cgicc::Cgicc&      cgiIn,
                                              HttpXmlDocument&   xmlOut,
                                              const WebUsers::RequestUserInfo& userInfo)
{
	__SUP_COUT__ << "requestType: " << requestType << ", "
	             << "userInfo.username_: " << userInfo.username_ << __E__;

	// Kafka and archive history requests are handled without failing when the plugin is busy
	//	(the live values need the plugin lock, see GetKafkaAlarms)
	if(requestType == "getKafkaAlarms" || requestType == "getKafkaAlarmTree" ||
	   requestType == "getArchiveHistory" || requestType == "getKafkaAlarmHistory" ||
	   requestType == "getArchiverStatus" || requestType == "acknowledgeKafkaAlarms")
	{
		try
		{
			if(requestType == "getKafkaAlarms" || requestType == "getKafkaAlarmTree")
			{
				if(requestType == "getKafkaAlarms")
					GetKafkaAlarms(cgiIn, xmlOut);
				else
					GetKafkaAlarmTree(cgiIn, xmlOut);
				// so that the page only offers acknowledge to who is allowed
				xmlOut.addTextElementToData(
				    "canAcknowledge",
				    (!CorePropertySupervisorBase::isReadOnly() &&
				     userInfo.permissionLevel_ >= WebUsers::PERMISSION_LEVEL_EXPERT)
				        ? "1"
				        : "0");
			}
			else if(requestType == "acknowledgeKafkaAlarms")
				AcknowledgeKafkaAlarms(cgiIn, xmlOut, userInfo);
			else if(requestType == "getKafkaAlarmHistory")
				GetKafkaAlarmHistory(cgiIn, xmlOut);
			else if(requestType == "getArchiverStatus")
				GetArchiverStatus(xmlOut);
			else
				GetArchiveHistory(cgiIn, xmlOut);
		}
		catch(const std::exception& e)
		{
			__SUP_SS__ << "Error occurred handling request '" << requestType
			           << "': " << e.what() << __E__;
			__SUP_COUT__ << ss.str();
			xmlOut.addTextElementToData("Error", ss.str());
		}
		return;
	}

	try
	{
		if(requestType != "getPages" && !pluginBusyMutex_.try_lock())
		{
			__SUP_SS__ << "Controls plugin is still initializing. Please try again in a "
			              "few minutes!"
			           << __E__;
			__SUP_SS_THROW__;
		}

		__SUP_COUT__ << "User name is " << userInfo.username_ << "." << __E__;
		__SUP_COUT__ << "User permission level for request '" << requestType << "' is "
		             << unsigned(userInfo.permissionLevel_)
		             << "(isAdmin=" << (userInfo.isAdmin() ? "Yes" : "No") << ")."
		             << __E__;

		// handle request per requestType
		handleRequest(requestType, xmlOut, cgiIn, userInfo);
	}
	catch(const std::runtime_error& e)
	{
		__SUP_SS__ << "Error occurred handling request '" << requestType
		           << "': " << e.what() << __E__;
		__SUP_COUT__ << ss.str();
		xmlOut.addTextElementToData("Error", ss.str());
	}
	catch(...)
	{
		__SS__ << "Unknown error occurred handling request '" << requestType << "!'"
		       << __E__;
		try
		{
			throw;
		}  //one more try to printout extra info
		catch(const std::exception& e)
		{
			ss << "Exception message: " << e.what();
		}
		catch(...)
		{
		}
		__SUP_COUT__ << ss.str();
		xmlOut.addTextElementToData("Error", ss.str());
	}

	pluginBusyMutex_.unlock();
	__SUP_COUT__ << __E__;
}  // end request()

//==============================================================================
void SlowControlsDashboardSupervisor::handleRequest(
    const std::string                Command,
    HttpXmlDocument&                 xmlOut,
    cgicc::Cgicc&                    cgiIn,
    const WebUsers::RequestUserInfo& userInfo)
{
	// return xml doc holding server response
	__SUP_COUT__ << __E__;

	if(Command == "poll")
	{
		std::string uid = CgiDataUtilities::getOrPostData(cgiIn, "uid");
		Poll(cgiIn, xmlOut, uid);
	}
	else if(Command == "getPvData")
	{
		Poll(cgiIn, xmlOut);
	}
	else if(Command == "userActivityHeartbeat")
	{
		// web client code should call this while user is building
		//	in Edit Mode.
		// Do nothing, just keep login alive
	}
	else if(Command == "generateUID")
	{
		std::string channelList = CgiDataUtilities::getOrPostData(cgiIn, "pvList");
		GenerateUID(cgiIn, xmlOut, channelList);
	}
	else if(Command == "isUserAdmin")
	{
		std::string json = std::string("{ \"message\": \"");
		json += (userInfo.isAdmin() ? "Yes" : "No");
		json += "\"}";
		xmlOut.addTextElementToData("JSON", json.c_str());
	}
	else if(Command == "getUserPermissions")
	{
		GetUserPermissions(cgiIn, xmlOut, userInfo);
	}
	else if(Command == "getPVSettings")
	{
		__SUP_COUT__ << "Channel settings requested from server! " << __E__;
		GetChannelSettings(cgiIn, xmlOut);
		xmlOut.addTextElementToData("id", CgiDataUtilities::getData(cgiIn, "id"));
	}
	else if(Command == "getPvArchiverData")
	{
		__SUP_COUT__ << "Archived Channel data requested from server! " << __E__;
		GetChannelArchiverData(cgiIn, xmlOut);
		xmlOut.addTextElementToData("id", CgiDataUtilities::getData(cgiIn, "id"));
	}
	else if(Command == "getList")
	{
		__SUP_COUT__ << "Channel List requested from server! " << __E__;
		GetList(cgiIn, xmlOut);
	}
	else if(Command == "getPages")
	{
		__SUP_COUT__ << "Requesting pages from server! " << __E__;
		GetPages(cgiIn, xmlOut);
	}
	else if(Command == "loadPage")
	{
		std::string page = CgiDataUtilities::getData(cgiIn, "Page");
		__SUP_COUT__ << this->getApplicationDescriptor()->getLocalId() << " " << page
		             << __E__;

		loadPage(cgiIn, xmlOut, page, userInfo);
	}
	else if(Command == "loadPhoebusPage")
	{
		std::string page = CgiDataUtilities::getData(cgiIn, "Page");
		__SUP_COUT__ << this->getApplicationDescriptor()->getLocalId() << " " << page
		             << __E__;

		loadPhoebusPage(cgiIn, xmlOut, page, userInfo);
	}
	else if(Command == "createControlsPage")
	{
		SaveControlsPage(cgiIn, xmlOut, userInfo);
	}
	else if(Command == "createPhoebusControlsPage")
	{
		SavePhoebusControlsPage(cgiIn, xmlOut, userInfo);
	}
	else if(Command == "getLastAlarmsData")
	{
		__SUP_COUT__ << "Last Alarms Data requested from server! " << __E__;
		GetLastAlarmsData(cgiIn, xmlOut);
		xmlOut.addTextElementToData("id", CgiDataUtilities::getData(cgiIn, "id"));
	}
	else if(Command == "getAlarmsLogData")
	{
		__SUP_COUT__ << "Alarms Log Data requested from server! " << __E__;
		GetAlarmsLogData(cgiIn, xmlOut);
		xmlOut.addTextElementToData("id", CgiDataUtilities::getData(cgiIn, "id"));
	}
	else if(Command == "getAlarmsCheck")
	{
		__SUP_COUT__ << "Alarms Data requested from server! " << __E__;
		GetAlarmsCheck(xmlOut);
	}
	else if(Command == "getChannelCommandInfo")
	{
		GetChannelCommandInfo(cgiIn, xmlOut, userInfo);
	}
	else if(Command == "setChannelValues")
	{
		SetChannelValues(cgiIn, xmlOut, userInfo);
	}
	else if(Command == "saveImageFile")
	{
		saveImageFile(cgiIn, xmlOut, userInfo);
	}
	else
	{
		__SUP_SS__ << "Request, " << Command
		           << ", not recognized by the Slow Controls Dashboard Supervisor (was "
		              "it intended for another Supervisor?)."
		           << __E__;
		__SUP_SS_THROW__;
	}

	__SUP_COUT__ << "" << __E__;
}  // end handleRequest()

//==============================================================================
void SlowControlsDashboardSupervisor::Poll(cgicc::Cgicc& cgiIn, HttpXmlDocument& xmlOut)
{
	std::string           channelList = CgiDataUtilities::postData(cgiIn, "pvList");
	std::set<std::string> channels;
	StringMacros::getSetFromString(channelList, channels);

	xmlOut.addTextElementToData("JSON", PollChannels_(channels));
}  //end Poll()

//==============================================================================
void SlowControlsDashboardSupervisor::Poll(cgicc::Cgicc& /*cgiIn*/,
                                           HttpXmlDocument& xmlOut,
                                           std::string      UID)
{
	__SUP_COUT__ << this->getApplicationDescriptor()->getLocalId() << " "
	             << "Polling on UID:" << UID << __E__;

	std::map<int, std::set<std::string>>::iterator mapReference;

	if(UID != "" && (mapReference = channelDependencyLookupMap_.find(std::stoi(UID))) !=
	                    channelDependencyLookupMap_
	                        .end())  // We have their current list of Channel Dependencies
	{
		uidPollTimeMap_.at(std::stoi(UID)) = std::time(NULL);

		xmlOut.addTextElementToData(
		    "JSON", PollChannels_(mapReference->second));  // add to response
	}
	else  // UID is not in our map so force them to generate a new one
	{
		xmlOut.addTextElementToData("JSON",
		                            "{ \"message\": \"NOT_FOUND\"}");  // add to response
	}
}  //end Poll()

//==============================================================================
std::string SlowControlsDashboardSupervisor::PollChannels_(
    std::set<std::string>& channels, bool resubscibe /*=true*/)
{
	std::string JSONMessage = "{ ";

	for(auto channel : channels)
	{
		// channel = channel.substr(0, channel.find(":"));

		__SUP_COUT__ << channel << __E__;

		std::array<std::string, 4> channelInformation =
		    interface_->getCurrentValue(channel);

		__SUP_COUT__ << channel << ": " << channelInformation[1] << " : "
		             << channelInformation[3] << __E__;

		if(channelInformation[0] != "NO_CHANGE")
		{
			//__SUP_COUT__ << "Reached" <<  __E__;
			JSONMessage += "\"" + channel + "\": {";
			JSONMessage += "\"Timestamp\":\"" + channelInformation[0] + "\",";
			JSONMessage += "\"Value\":\"" + channelInformation[1] + "\",";
			JSONMessage += "\"Status\":\"" + channelInformation[2] + "\",";
			JSONMessage += "\"Severity\":\"" + channelInformation[3] + "\"},";
		}
		else
		{
			__SUP_COUT__ << "No change in value since last poll: " << channel << __E__;
		}

		// Handle Channels that disconnect, etc
		if(channelInformation[3] == "INVALID" && resubscibe)
		{
			interface_->unsubscribe(channel);
			interface_->subscribe(channel);
		}
	}

	JSONMessage = JSONMessage.substr(0, JSONMessage.length() - 1);
	JSONMessage += "}";
	__SUP_COUT__ << JSONMessage << __E__;
	return JSONMessage;
}  //end PollChannels_()

//==============================================================================
void SlowControlsDashboardSupervisor::GetChannelSettings(cgicc::Cgicc&    cgiIn,
                                                         HttpXmlDocument& xmlOut)
{
	std::string channelList = CgiDataUtilities::postData(cgiIn, "pvList");

	__SUP_COUT__ << this->getApplicationDescriptor()->getLocalId() << " "
	             << "Getting settings for " << channelList << __E__;

	std::string JSONMessage = "{ ";

	__SUP_COUT__ << "**********************" << channelList.size() << __E__;
	if(channelList.size() > 0)
	{
		std::string channel;
		size_t      pos = 0;
		size_t      nextPos;
		while((nextPos = channelList.find(",", pos)) != std::string::npos)
		{
			channel = channelList.substr(pos, nextPos - pos);

			__SUP_COUT__ << channel << __E__;

			std::array<std::string, 9> channelSettings = interface_->getSettings(channel);

			JSONMessage += "\"" + channel + "\": {";
			JSONMessage += "\"Units\": \"" + channelSettings[0] + "\",";
			JSONMessage += "\"Upper_Display_Limit\": \"" + channelSettings[1] + "\",";
			JSONMessage += "\"Lower_Display_Limit\": \"" + channelSettings[2] + "\",";
			JSONMessage += "\"Upper_Alarm_Limit\": \"" + channelSettings[3] + "\",";
			JSONMessage += "\"Upper_Warning_Limit\": \"" + channelSettings[4] + "\",";
			JSONMessage += "\"Lower_Warning_Limit\": \"" + channelSettings[5] + "\",";
			JSONMessage += "\"Lower_Alarm_Limit\": \"" + channelSettings[6] + "\",";
			JSONMessage += "\"Upper_Control_Limit\": \"" + channelSettings[7] + "\",";
			JSONMessage += "\"Lower_Control_Limit\": \"" + channelSettings[8] + "\"},";

			pos = nextPos + 1;
		}

		JSONMessage = JSONMessage.substr(0, JSONMessage.length() - 1);
		JSONMessage += "}";

		__SUP_COUT__ << JSONMessage << __E__;
		xmlOut.addTextElementToData("JSON", JSONMessage);  // add to response
	}
	else
	{
		__SUP_COUT__ << "Did not find any settings because Channel list is length zero!"
		             << __E__;

		xmlOut.addTextElementToData(
		    "JSON", "{ \"message\": \"GetPVSettings\"}");  // add to response
	}
}  //end GetChannelSettings()

//==============================================================================
void SlowControlsDashboardSupervisor::GetChannelArchiverData(cgicc::Cgicc&    cgiIn,
                                                             HttpXmlDocument& xmlOut)
{
	__SUP_COUT__ << "Requesting archived data!" << __E__;

	std::string channelList = CgiDataUtilities::postData(cgiIn, "pvList");
	int         startTime   = stoi(CgiDataUtilities::postData(cgiIn, "startTime"));
	int         endTime     = stoi(CgiDataUtilities::postData(cgiIn, "endTime"));

	__SUP_COUT__ << this->getApplicationDescriptor()->getLocalId() << " "
	             << "Getting History for " << channelList << " start time: " << startTime
	             << " end time: " << endTime << __E__;

	__SUP_COUT__ << "channelList.size(): " << channelList.size() << __E__;
	if(channelList.size() > 0 && startTime > 0 && endTime > 0)
	{
		std::string channel;
		size_t      pos = 0;
		size_t      nextPos;
		while((nextPos = channelList.find(",", pos)) != std::string::npos)
		{
			channel = channelList.substr(pos, nextPos - pos);

			__SUP_COUT__ << "Getting History for " << channel << __E__;

			std::vector<std::vector<std::string>> channelInformation =
			    interface_->getChannelHistory(channel, startTime, endTime);

			for(auto channelData : channelInformation)
			{
				std::string JSONMessage = "{ ";
				JSONMessage += "\"" + channel + "\": {";
				JSONMessage += "\"Timestamp\":\"" + channelData[0] + "\",";
				JSONMessage += "\"Value\":\"" + channelData[1] + "\",";
				JSONMessage += "\"Status\":\"" + channelData[2] + "\",";
				JSONMessage += "\"Severity\":\"" + channelData[3] + "\"},";

				JSONMessage = JSONMessage.substr(0, JSONMessage.length() - 1);
				JSONMessage += "}";
				xmlOut.addTextElementToData("JSON", JSONMessage);  // add to response
			}
			//__SUP_COUT__ << JSONMessage << __E__;
			pos = nextPos + 1;
		}
	}
	else
	{
		__SUP_COUT__ << "Did not find any data because Channel list is length zero!"
		             << __E__;

		xmlOut.addTextElementToData(
		    "JSON", "{ \"message\": \"GetChannelArchiverData\"}");  // add to response
	}
}  // end GetChannelArchiverData()

//==============================================================================
void SlowControlsDashboardSupervisor::GetLastAlarmsData(cgicc::Cgicc&    cgiIn,
                                                        HttpXmlDocument& xmlOut)
{
	__SUP_COUT__ << "Requesting last alarms data!" << __E__;

	std::string channelList = CgiDataUtilities::postData(cgiIn, "pvList");

	__SUP_COUT__ << this->getApplicationDescriptor()->getLocalId() << " "
	             << "Getting last Alarms for " << channelList << __E__;
	__SUP_COUT__ << "channelList.size(): " << channelList.size() << __E__;

	std::vector<std::vector<std::string>> alarms;

	// create lambda function to fill JSONMessage
	std::function<void(HttpXmlDocument&, std::vector<std::vector<std::string>>&)>
	    jsonFiller = [](HttpXmlDocument&                       xmlOut,
	                    std::vector<std::vector<std::string>>& alarms) {
		    if(alarms.size())
			    for(auto& alarmRow : alarms)
			    {
				    std::string JSONMessage = "{ ";
				    JSONMessage += "\"id\":\"" + alarmRow[0] + "\",";
				    JSONMessage += "\"pvName\":\"" + alarmRow[1] + "\",";
				    JSONMessage += "\"pvDescription\":\"" + alarmRow[2] + "\",";
				    JSONMessage += "\"pvValue\":\"" + alarmRow[3] + "\",";
				    JSONMessage += "\"pvStatus\":\"" + alarmRow[4] + "\",";
				    JSONMessage += "\"pvSeverity\":\"" + alarmRow[5] + "\",";
				    JSONMessage += "\"pvTime\":\"" + alarmRow[6] + "\",";

				    JSONMessage = JSONMessage.substr(0, JSONMessage.length() - 1);
				    JSONMessage += "}";
				    xmlOut.addTextElementToData("JSON", JSONMessage);  // add to response
				    // __SUP_COUT__ << JSONMessage << __E__;
			    }
	    };

	if(channelList.size() > 0)
	{
		std::string channel;
		size_t      pos = 0;
		size_t      nextPos;
		while((nextPos = channelList.find(",", pos)) != std::string::npos)
		{
			channel = channelList.substr(pos, nextPos - pos);

			alarms = interface_->getLastAlarms(channel);
			__SUP_COUT__ << "get Last Alarms for channel: " << channel << __E__;
			jsonFiller(xmlOut, alarms);
			pos = nextPos + 1;
		}
	}
	else
	{
		alarms = interface_->getLastAlarms("");
		__SUP_COUT__ << "get Last Alarms for all channels" << __E__;
		jsonFiller(xmlOut, alarms);
	}
}  // end GetLastAlarmsData()

//==============================================================================
void SlowControlsDashboardSupervisor::GetAlarmsCheck(HttpXmlDocument& xmlOut)
{
	__SUP_COUT__ << "Requesting alarms check cache data!" << __E__;

	std::string JSONMessage = "{ ";
	JSONMessage += "\"last_check\":" +
	               std::to_string(std::chrono::duration_cast<std::chrono::seconds>(
	                                  alarms_timestamp_.time_since_epoch())
	                                  .count()) +
	               ",";
	JSONMessage += "\"total\":" + std::to_string(alarms_.size()) + ",";
	JSONMessage += "\"alarms\": [";
	unsigned int nactive = 0;
	if(alarms_.size())
	{
		for(auto& alarmRow : alarms_)
		{
			JSONMessage += "{ ";
			JSONMessage += "\"name\":\"" + alarmRow[0] + "\",";
			if(alarmRow.size() > 9)
			{  // alarm present
				++nactive;
				JSONMessage += "\"time\":\"" + alarmRow[1] + "\",";
				JSONMessage += "\"value\":\"" + alarmRow[2] + "\",";
				JSONMessage += "\"status\":\"" + alarmRow[3] + "\",";
				JSONMessage += "\"severity\":\"" + alarmRow[4] + "\",";
			}
			JSONMessage =
			    JSONMessage.substr(0, JSONMessage.length() - 1);  // get rid of last ,
			JSONMessage += "},";
		}  //end alarm loop
		JSONMessage =
		    JSONMessage.substr(0, JSONMessage.length() - 1);  // get rid of last ,
	}
	JSONMessage += "], \"nactive\": " + std::to_string(nactive);
	JSONMessage += "}";
	xmlOut.addTextElementToData("JSON", JSONMessage);  // add to response
}  // end GetAlarmsCheck()

//==============================================================================
/// GetKafkaAlarms
///	Returns the Phoebus alarm state read from Kafka, as (URI encoded) JSON.
///
///	Parameters:
///		topic		:= Phoebus alarm configuration name (empty for all)
///		severities	:= comma-separated severities to include (empty for all except OK)
///		showAck		:= 1 to include acknowledged alarms
///		filter		:= text to search for in pv path, description and message
///		currentOk	:= 1 to include only the alarms of pvs that are OK now (latched alarms)
///		maxRows		:= maximum number of alarms to return
///
///	The live value of each returned pv is added (from the controls plugin).
void SlowControlsDashboardSupervisor::GetKafkaAlarms(cgicc::Cgicc&    cgiIn,
                                                     HttpXmlDocument& xmlOut)
{
	std::set<std::string> severities;
	StringMacros::getSetFromString(CgiDataUtilities::getOrPostData(cgiIn, "severities"),
	                               severities);
	severities.erase("");

	size_t maxRows = CgiDataUtilities::getOrPostDataAsInt(cgiIn, "maxRows");
	if(maxRows < 1 || maxRows > 10000)
		maxRows = 500;

	// the live values come from the plugin, so not available while the plugin is busy (e.g., initializing)
	std::unique_lock<std::mutex> pluginLock(pluginBusyMutex_, std::defer_lock);
	for(int i = 0; i < 50 && !pluginLock.try_lock(); ++i)
		usleep(10 * 1000);
	const bool pluginBusy = !pluginLock.owns_lock();
	std::function<std::string(const std::string&, const std::string&, time_t)>
	    liveFields = [this, pluginBusy](const std::string& pv,
	                                    const std::string& textPv,
	                                    time_t             alarmTime) {
		    return getAlarmLiveJSONFields(pv, textPv, alarmTime, pluginBusy);
	    };

	xmlOut.addTextElementToData(
	    "JSON",
	    StringMacros::encodeURIComponent(kafkaAlarmReader_.getAlarmsJSON(
	        CgiDataUtilities::getOrPostData(cgiIn, "topic"),
	        severities,
	        CgiDataUtilities::getOrPostData(cgiIn, "showAck") == "1",
	        StringMacros::decodeURIComponent(
	            CgiDataUtilities::getOrPostData(cgiIn, "filter")),
	        CgiDataUtilities::getOrPostData(cgiIn, "currentOk") == "1",
	        maxRows,
	        liveFields)));
}  // end GetKafkaAlarms()

//==============================================================================
/// AcknowledgeKafkaAlarms
///	Sends the acknowledge (or unacknowledge) command to the Phoebus alarm servers,
/// 	through Kafka. Only for users with expert permission level, and never from a
/// 	read-only supervisor. Returns (URI encoded) JSON with sentCount, skippedCount and error.
///
///	Parameters:
///		command		:= acknowledge or unacknowledge
///		mode		:= selected (the alarms in paths), or filter (all alarms that match the filter)
///		paths		:= for mode selected, newline-separated alarm paths, e.g. /Calo/path/to/pv
///		topic, severities, showAck, filter := for mode filter, as for GetKafkaAlarms
///		currentOk	:= 1 to only act on the alarms of pvs that are OK now (both modes): for
///						mode selected, also for the alarms below the selected nodes
///		expectedCount := for mode filter, the count of alarms that the user confirmed
void SlowControlsDashboardSupervisor::AcknowledgeKafkaAlarms(
    cgicc::Cgicc&                    cgiIn,
    HttpXmlDocument&                 xmlOut,
    const WebUsers::RequestUserInfo& userInfo)
{
	if(CorePropertySupervisorBase::isReadOnly() ||
	   userInfo.permissionLevel_ < WebUsers::PERMISSION_LEVEL_EXPERT ||
	   userInfo.username_ == "")
	{
		__SUP_SS__
		    << "Alarms can only be acknowledged by a logged-in user with expert "
		       "permission level ("
		    << unsigned(WebUsers::PERMISSION_LEVEL_EXPERT)
		    << "), and not from a read-only supervisor. The permission level of user '"
		    << userInfo.username_ << "' is " << unsigned(userInfo.permissionLevel_) << "."
		    << __E__;
		__SUP_SS_THROW__;
	}

	const std::string command = CgiDataUtilities::getOrPostData(cgiIn, "command");
	const std::string mode    = CgiDataUtilities::getOrPostData(cgiIn, "mode");
	if((command != "acknowledge" && command != "unacknowledge") ||
	   (mode != "selected" && mode != "filter"))
	{
		__SUP_SS__ << "Illegal alarm command '" << command << "' or mode '" << mode
		           << "'." << __E__;
		__SUP_SS_THROW__;
	}
	const bool acknowledge   = command == "acknowledge";
	const bool onlyCurrentOk = CgiDataUtilities::getOrPostData(cgiIn, "currentOk") == "1";

	std::string json;
	if(mode == "selected")
	{
		std::vector<std::string> paths;
		std::istringstream       pathStream(StringMacros::decodeURIComponent(
		    CgiDataUtilities::getOrPostData(cgiIn, "paths")));
		std::string              path;
		while(std::getline(pathStream, path))
			if(path != "")
				paths.push_back(path);

		__SUP_COUT_INFO__ << "User '" << userInfo.username_ << "' requested to "
		                  << command << " " << paths.size() << " selected alarms"
		                  << (onlyCurrentOk ? " (only of pvs that are OK now)." : ".")
		                  << __E__;
		json = kafkaAlarmReader_.sendAcknowledgeJSON(
		    acknowledge, userInfo.username_, paths, onlyCurrentOk);
	}
	else
	{
		std::set<std::string> severities;
		StringMacros::getSetFromString(
		    CgiDataUtilities::getOrPostData(cgiIn, "severities"), severities);
		severities.erase("");
		const std::string topic  = CgiDataUtilities::getOrPostData(cgiIn, "topic");
		const std::string filter = StringMacros::decodeURIComponent(
		    CgiDataUtilities::getOrPostData(cgiIn, "filter"));

		__SUP_COUT_INFO__ << "User '" << userInfo.username_ << "' requested to "
		                  << command << " all alarms that match configuration '" << topic
		                  << "', severities {" << StringMacros::setToString(severities)
		                  << "}, text '" << filter << "'"
		                  << (onlyCurrentOk ? " (only of pvs that are OK now)." : ".")
		                  << __E__;
		json = kafkaAlarmReader_.sendAcknowledgeByFilterJSON(
		    acknowledge,
		    userInfo.username_,
		    topic,
		    severities,
		    CgiDataUtilities::getOrPostData(cgiIn, "showAck") == "1",
		    filter,
		    onlyCurrentOk,
		    CgiDataUtilities::getOrPostDataAsInt(cgiIn, "expectedCount"));
	}
	xmlOut.addTextElementToData("JSON", StringMacros::encodeURIComponent(json));
}  // end AcknowledgeKafkaAlarms()

//==============================================================================
/// GetKafkaAlarmTree
///	Returns the rows of the Phoebus alarm tree read from Kafka, as (URI encoded) JSON.
///
///	Parameters:
///		topic, severities, showAck, filter, currentOk := as for GetKafkaAlarms
///		showAll		:= 1 to list also the nodes and pvs that are not in alarm
///		open		:= newline-separated paths of the open nodes (their children are listed)
///		openRoots	:= 1 to open the root of each alarm configuration
///		maxRows		:= maximum number of rows to return
void SlowControlsDashboardSupervisor::GetKafkaAlarmTree(cgicc::Cgicc&    cgiIn,
                                                        HttpXmlDocument& xmlOut)
{
	std::set<std::string> severities;
	StringMacros::getSetFromString(CgiDataUtilities::getOrPostData(cgiIn, "severities"),
	                               severities);
	severities.erase("");

	std::set<std::string> openPaths;
	{
		std::istringstream pathStream(StringMacros::decodeURIComponent(
		    CgiDataUtilities::getOrPostData(cgiIn, "open")));
		std::string        path;
		while(std::getline(pathStream, path) && openPaths.size() < 2000)
			if(path != "")
				openPaths.insert(path);
	}

	size_t maxRows = CgiDataUtilities::getOrPostDataAsInt(cgiIn, "maxRows");
	if(maxRows < 1 || maxRows > 10000)
		maxRows = 3000;

	// the live values come from the plugin, so not available while the plugin is busy (e.g., initializing)
	std::unique_lock<std::mutex> pluginLock(pluginBusyMutex_, std::defer_lock);
	for(int i = 0; i < 50 && !pluginLock.try_lock(); ++i)
		usleep(10 * 1000);
	const bool pluginBusy = !pluginLock.owns_lock();
	std::function<std::string(const std::string&, const std::string&, time_t)>
	    liveFields = [this, pluginBusy](const std::string& pv,
	                                    const std::string& textPv,
	                                    time_t             alarmTime) {
		    return getAlarmLiveJSONFields(pv, textPv, alarmTime, pluginBusy);
	    };

	xmlOut.addTextElementToData(
	    "JSON",
	    StringMacros::encodeURIComponent(kafkaAlarmReader_.getAlarmTreeJSON(
	        CgiDataUtilities::getOrPostData(cgiIn, "topic"),
	        severities,
	        CgiDataUtilities::getOrPostData(cgiIn, "showAck") == "1",
	        StringMacros::decodeURIComponent(
	            CgiDataUtilities::getOrPostData(cgiIn, "filter")),
	        CgiDataUtilities::getOrPostData(cgiIn, "currentOk") == "1",
	        CgiDataUtilities::getOrPostData(cgiIn, "showAll") == "1",
	        openPaths,
	        CgiDataUtilities::getOrPostData(cgiIn, "openRoots") == "1",
	        maxRows,
	        liveFields)));
}  // end GetKafkaAlarmTree()

//==============================================================================
/// GetArchiveHistory
///	Returns the history of one pv read from the archiver database, as (URI encoded) JSON.
///
///	Parameters:
///		pv			:= pv name
///		from, to	:= time window [s since epoch]
void SlowControlsDashboardSupervisor::GetArchiveHistory(cgicc::Cgicc&    cgiIn,
                                                        HttpXmlDocument& xmlOut)
{
	const std::string pv =
	    StringMacros::decodeURIComponent(CgiDataUtilities::getOrPostData(cgiIn, "pv"));
	const double now  = time(0);
	double       to   = atof(CgiDataUtilities::getOrPostData(cgiIn, "to").c_str());
	double       from = atof(CgiDataUtilities::getOrPostData(cgiIn, "from").c_str());
	if(!(to > 0) || to > now + 60)
		to = now + 60;
	if(!(from > 0) || !(from < to))
		from = to - 3600;

	if(pv == "" || pv.size() > 200)
	{
		__SUP_SS__ << "Illegal pv name for archive history request." << __E__;
		__SUP_SS_THROW__;
	}

	// Note: no plugin lock, since the plugin call is independent of the plugin state
	xmlOut.addTextElementToData("JSON",
	                            StringMacros::encodeURIComponent(
	                                interface_->getChannelHistoryJSON(pv, from, to)));
}  // end GetArchiveHistory()

//==============================================================================
/// GetArchiverStatus
///	Returns the result of the check that the archiver works (e.g., for the EPICS plugin:
/// 	the archive engine writes, and the reference pvs are archived), as (URI encoded)
/// 	JSON. The check runs in the plugin in the background, so the reply is immediate.
///
///	Supervisor properties (set by the expert in the configuration):
///		ArchiverCheckPVs 		:= comma-separated reference pvs, that change often
///		ArchiverEngineStatusURL := status page of the archive engine (if empty, the plugin
///									default)
void SlowControlsDashboardSupervisor::GetArchiverStatus(HttpXmlDocument& xmlOut)
{
	const std::string pvs =
	    CorePropertySupervisorBase::getSupervisorProperty("ArchiverCheckPVs", "");
	const std::string engineURL =
	    CorePropertySupervisorBase::getSupervisorProperty("ArchiverEngineStatusURL", "");

	// Note: no plugin lock, since the plugin call is independent of the plugin state
	xmlOut.addTextElementToData(
	    "JSON",
	    StringMacros::encodeURIComponent(interface_->getList("archiverStatus?pvs=" + pvs +
	                                                         "&engineURL=" + engineURL)));
}  // end GetArchiverStatus()

//==============================================================================
/// GetKafkaAlarmHistory
///	Returns the most recent entries of the history of the Phoebus alarm system (as logged
/// 	from Kafka to the archiver database by the alarm logger), as (URI encoded) JSON.
///
///	Parameters:
///		type		:= commands (e.g., acknowledge), states, configs or texts (of the
///						alarms, e.g. the ots errors)
///		filter		:= text to search for in the entries
///		maxRows		:= maximum number of entries to return
void SlowControlsDashboardSupervisor::GetKafkaAlarmHistory(cgicc::Cgicc&    cgiIn,
                                                           HttpXmlDocument& xmlOut)
{
	const std::string type   = CgiDataUtilities::getOrPostData(cgiIn, "type");
	const std::string filter = StringMacros::decodeURIComponent(
	    CgiDataUtilities::getOrPostData(cgiIn, "filter"));
	size_t maxRows = CgiDataUtilities::getOrPostDataAsInt(cgiIn, "maxRows");
	if(maxRows < 1 || maxRows > 10000)
		maxRows = 500;

	if(filter.size() > 200)
	{
		__SUP_SS__ << "Illegal filter for alarm history request." << __E__;
		__SUP_SS_THROW__;
	}

	// Note: no plugin lock, since the plugin call is independent of the plugin state
	xmlOut.addTextElementToData(
	    "JSON",
	    StringMacros::encodeURIComponent(
	        interface_->getAlarmHistoryJSON(type, filter, maxRows)));
}  // end GetKafkaAlarmHistory()

//==============================================================================
namespace
{
/// The maximum count of channels of one command request
const size_t MAX_COMMAND_CHANNELS = 200;

/// One line of the channel command rules file: value may be written to the channels that
///	match the regular expression, if each of the required channels has the required value
struct ChannelCommandRule
{
	std::regex  channel;
	std::string value;
	std::vector<std::pair<std::string, std::string>>
	    requirements;  // channel (may refer to the groups of the regular expression, e.g. $1) and value
};

//==============================================================================
/// Returns text with its control characters replaced by spaces, since they are illegal
/// 	in JSON (e.g., a value of a PV in the reason of a refused command)
std::string withoutControlCharacters(std::string text)
{
	for(auto& c : text)
		if((unsigned char)c < 0x20 || c == 0x7f)
			c = ' ';
	return text;
}  // end withoutControlCharacters()

//==============================================================================
/// Returns true if the two values of a channel are the same number or the same text
bool isSameChannelValue(const std::string& a, const std::string& b)
{
	char *       endA = NULL, *endB = NULL;
	const double numberA = strtod(a.c_str(), &endA);
	const double numberB = strtod(b.c_str(), &endB);
	if(a.size() && b.size() && *endA == '\0' && *endB == '\0')
		return numberA == numberB;
	return a == b;
}  // end isSameChannelValue()

//==============================================================================
/// loadChannelCommandRulesFile
///	Appends to rules the rules of a channel command rules file and returns true, or sets
/// 	problem and returns false if the file can not be read or any of its lines is illegal.
///
///	One rule per line, fields separated by semicolon (lines that start with # are comments):
///		channel regular expression ; value ; required channel = value ; ...
///	The first rule that matches both channel (whole name) and value decides, e.g.:
///		Mu2e:CALO:(HV|LV):(D[01]:P[01]:C[0-4]:S[01]):ENABLE ; 0
///		Mu2e:CALO:HV:(D[01]:P[01]:C[0-4]:S[01]):ENABLE ; 1 ; Mu2e:CALO:INTERLOCK:PERMIT = 1 ; Mu2e:CALO:LV:$1:STAT = ON
bool loadChannelCommandRulesFile(const std::string&               fileName,
                                 std::vector<ChannelCommandRule>& rules,
                                 std::string&                     problem)
{
	std::ifstream file(fileName);
	if(!file.is_open())
	{
		problem = "the channel command rules file " + fileName + " can not be read";
		return false;
	}

	std::string line;
	for(size_t lineNumber = 1; std::getline(file, line); ++lineNumber)
	{
		StringMacros::trim(line);
		if(line == "" || line[0] == '#')
			continue;

		std::vector<std::string> fields;
		std::istringstream       lineStream(line);
		for(std::string field; std::getline(lineStream, field, ';');)
			fields.push_back(StringMacros::trim(field));

		ChannelCommandRule rule;
		bool legal = fields.size() >= 2 && fields[0] != "" && fields[1] != "";
		for(size_t f = 2; legal && f < fields.size(); ++f)
		{
			const size_t equal = fields[f].find('=');
			if(equal == std::string::npos)
			{
				legal = false;
				break;
			}
			std::string channel = fields[f].substr(0, equal);
			std::string value   = fields[f].substr(equal + 1);
			StringMacros::trim(channel);
			StringMacros::trim(value);
			legal = channel != "" && value != "";
			rule.requirements.push_back(std::make_pair(channel, value));
		}
		if(legal)
			try
			{
				rule.channel = std::regex(fields[0]);
				rule.value   = fields[1];
			}
			catch(const std::exception&)
			{
				legal = false;
			}

		if(!legal)
		{
			problem = "line " + std::to_string(lineNumber) +
			          " of the channel command rules file " + fileName + " is illegal";
			return false;
		}
		rules.push_back(rule);
	}
	return true;
}  // end loadChannelCommandRulesFile()

//==============================================================================
/// loadChannelCommandRules
///	Returns the rules of all the channel command rules files, i.e., the file
/// 	channelCommandRules.txt in each folder of the masks of the user web pages (in
/// 	alphabetical order of the folders), see loadChannelCommandRulesFile().
///	The files are read at each call so that they can be changed while running. Without
/// 	files, or if any line of any file is illegal, there are no rules (i.e., no channel
/// 	can be written) and problem is set.
std::vector<ChannelCommandRule> loadChannelCommandRules(std::string& problem)
{
	std::vector<ChannelCommandRule> rules;
	problem = "";

	const std::string     directory = CHANNEL_COMMAND_RULES_DIRECTORY;
	std::set<std::string> fileNames;  // sorted
	DIR*                  dir = opendir(directory.c_str());
	if(dir)
	{
		struct dirent* entry;
		struct stat    fileStat;
		while((entry = readdir(dir)))
		{
			const std::string fileName =
			    directory + entry->d_name + "/" + CHANNEL_COMMAND_RULES_FILE_NAME;
			if(entry->d_name[0] != '.' && stat(fileName.c_str(), &fileStat) == 0)
				fileNames.insert(fileName);
		}
		closedir(dir);
	}

	if(fileNames.empty())
		problem = "there is no channel command rules file " + directory + "<view>/" +
		          CHANNEL_COMMAND_RULES_FILE_NAME;

	for(const auto& fileName : fileNames)
		if(!loadChannelCommandRulesFile(fileName, rules, problem))
		{
			rules.clear();
			break;
		}
	return rules;
}  // end loadChannelCommandRules()
}  // end anonymous namespace

//==============================================================================
/// checkChannelCommand
///	Returns an empty string if the rules allow to write value to the channel now, else
/// 	the reason of the refusal, see loadChannelCommandRules().
///	If onlyRequestChannels, then value is ignored and the channel and the channels
/// 	required by its rules are only requested from the plugin, so that they are
/// 	connected when the command is given.
///
///	Note: must be called with the plugin lock.
std::string SlowControlsDashboardSupervisor::checkChannelCommand(
    const std::string& channel, const std::string& value, bool onlyRequestChannels)
{
	std::string                           problem;
	const std::vector<ChannelCommandRule> rules = loadChannelCommandRules(problem);
	if(problem != "")
		return problem;

	for(const auto& rule : rules)
	{
		std::smatch match;
		if(!std::regex_match(channel, match, rule.channel))
			continue;
		if(onlyRequestChannels)
			interface_->getCurrentValue(channel);
		else if(!isSameChannelValue(rule.value, value))
			continue;

		for(const auto& requirement : rule.requirements)
		{
			const std::string required = match.format(requirement.first);
			// Time, Value, Status, Severity
			const std::array<std::string, 4> current =
			    interface_->getCurrentValue(required);
			if(onlyRequestChannels)
				continue;

			if(current[0] == "PV Not Found" || current[1] == "NF")
				return "it requires " + required + " = " + requirement.second +
				       ", which is not known to the controls plugin";
			if(current[2] == "DC" || current[0] == "N/a")
				return "it requires " + required + " = " + requirement.second +
				       ", which is not connected";
			if(current[3] == "INVALID")
				return "it requires " + required + " = " + requirement.second +
				       ", which is invalid";
			if(!isSameChannelValue(current[1], requirement.second))
				return "it requires " + required + " = " + requirement.second +
				       ", which is " + current[1];
		}
		if(!onlyRequestChannels)
			return "";  // the first rule that matches channel and value decides
	}

	return onlyRequestChannels ? "" : "the channel command rules do not allow this value";
}  // end checkChannelCommand()

//==============================================================================
/// GetChannelCommandInfo
///	Tells the page if the user may command channels, see SetChannelValues(): returns
/// 	JSON with canCommand and, if not, the reason.
///	If the user may, the channels of pvList (and the channels that their rules require)
/// 	are requested from the plugin, so that they are connected when the command is given.
void SlowControlsDashboardSupervisor::GetChannelCommandInfo(
    cgicc::Cgicc&                    cgiIn,
    HttpXmlDocument&                 xmlOut,
    const WebUsers::RequestUserInfo& userInfo)
{
	std::string reason;
	if(CorePropertySupervisorBase::isReadOnly())
		reason = "the supervisor is read-only";
	else if(userInfo.permissionLevel_ < WebUsers::PERMISSION_LEVEL_EXPERT ||
	        userInfo.username_ == "")
		reason = "commands are only for logged-in users with expert permission level";
	else
		loadChannelCommandRules(reason);

	if(reason == "")
	{
		std::set<std::string> channels;
		StringMacros::getSetFromString(
		    CgiDataUtilities::postData(cgiIn, "pvList"), channels, {','});
		channels.erase("");
		if(channels.size() <= MAX_COMMAND_CHANNELS)
			for(const auto& channel : channels)
				checkChannelCommand(channel, "" /*value*/, true /*onlyRequestChannels*/);
	}

	xmlOut.addTextElementToData(
	    "JSON",
	    StringMacros::encodeURIComponent(
	        std::string("{\"canCommand\":") + (reason == "" ? "true" : "false") +
	        ",\"reason\":\"" +
	        StringMacros::escapeJSONStringEntities(withoutControlCharacters(reason)) +
	        "\"}"));
}  // end GetChannelCommandInfo()

//==============================================================================
/// SetChannelValues
///	Writes value to the channels of pvList (comma-separated), e.g. to switch power
/// 	supplies on or off. Only for users with expert permission level, and never from a
/// 	read-only supervisor.
///	Each channel is written only if the channel command rules file allows it, see
/// 	loadChannelCommandRules(): the rules are the list of the channels that can be
/// 	written, with the conditions (e.g., the permit of an interlock) to write each value.
///	Returns (URI encoded) JSON with writtenCount and refused, the array of { pv, reason }.
///
///	Note: the effect of the write is not awaited, the page follows the state of the channels.
void SlowControlsDashboardSupervisor::SetChannelValues(
    cgicc::Cgicc&                    cgiIn,
    HttpXmlDocument&                 xmlOut,
    const WebUsers::RequestUserInfo& userInfo)
{
	if(CorePropertySupervisorBase::isReadOnly() ||
	   userInfo.permissionLevel_ < WebUsers::PERMISSION_LEVEL_EXPERT ||
	   userInfo.username_ == "")
	{
		__SUP_SS__
		    << "Channels can only be commanded by a logged-in user with expert "
		       "permission level ("
		    << unsigned(WebUsers::PERMISSION_LEVEL_EXPERT)
		    << "), and not from a read-only supervisor. The permission level of user '"
		    << userInfo.username_ << "' is " << unsigned(userInfo.permissionLevel_) << "."
		    << __E__;
		__SUP_SS_THROW__;
	}

	std::string value = CgiDataUtilities::postData(cgiIn, "value");
	StringMacros::trim(value);
	std::set<std::string> channels;
	StringMacros::getSetFromString(
	    CgiDataUtilities::postData(cgiIn, "pvList"), channels, {','});
	channels.erase("");
	if(value == "" || channels.empty() || channels.size() > MAX_COMMAND_CHANNELS)
	{
		__SUP_SS__ << "Illegal channel command: value '" << value << "' for "
		           << channels.size() << " channels (at most " << MAX_COMMAND_CHANNELS
		           << ")." << __E__;
		__SUP_SS_THROW__;
	}

	__SUP_COUT_INFO__ << "User '" << userInfo.username_ << "' requested to write '"
	                  << value << "' to " << channels.size()
	                  << " channels: " << StringMacros::setToString(channels) << __E__;

	size_t      writtenCount = 0;
	std::string refused;
	for(const auto& channel : channels)
	{
		std::string reason = checkChannelCommand(channel, value);
		if(reason == "")
			reason = interface_->setChannelValue(channel, value);
		reason = withoutControlCharacters(reason);
		if(reason == "")
		{
			++writtenCount;
			continue;
		}

		__SUP_COUT_WARN__ << "Refused to write '" << value << "' to " << channel
		                  << " for user '" << userInfo.username_ << "': " << reason
		                  << __E__;
		refused += std::string(refused == "" ? "" : ",") + "{\"pv\":\"" +
		           StringMacros::escapeJSONStringEntities(channel) + "\",\"reason\":\"" +
		           StringMacros::escapeJSONStringEntities(reason) + "\"}";
	}

	__SUP_COUT_INFO__ << "Wrote '" << value << "' to " << writtenCount << " of "
	                  << channels.size() << " channels for user '" << userInfo.username_
	                  << "'." << __E__;

	xmlOut.addTextElementToData("JSON",
	                            StringMacros::encodeURIComponent(
	                                "{\"writtenCount\":" + std::to_string(writtenCount) +
	                                ",\"refused\":[" + refused + "]}"));
}  // end SetChannelValues()

//==============================================================================
/// getAlarmLiveJSONFields
///	Returns JSON fields (no braces) with the live value of the pv of an alarm (see
/// 	getLiveJSONFields) and, if the alarm has a text pv:
///		textPv			:= the text pv
///		liveText...		:= the live value of the text pv (liveTextValue, liveTextTime, ...)
///		alarmText, alarmTextTime := the text written when the alarm was raised, from the
///							history of the text pv (the alarm logger), if any
///
///	The text of an alarm does not change, so it is kept once found. If not found, it is
/// 	looked for again (the alarm logger may not have written it yet) at most every
/// 	ALARM_TEXT_RETRY_S, until ALARM_TEXT_WAIT_S after the alarm time.
///
///	Note: must be called with the plugin lock, if pluginBusy is false.
std::string SlowControlsDashboardSupervisor::getAlarmLiveJSONFields(
    const std::string& pv, const std::string& textPv, time_t alarmTime, bool pluginBusy)
{
	const time_t ALARM_TEXT_RETRY_S = 15, ALARM_TEXT_WAIT_S = 600;
	const size_t MAX_ALARM_TEXTS = 2000;

	auto busyFields = [](const std::string& prefix) {
		return "\"" + prefix + "Value\":\"\",\"" + prefix + "Time\":0,\"" + prefix +
		       "Severity\":\"\",\"" + prefix +
		       "State\":\"the controls plugin is busy (e.g., initializing)\"";
	};

	std::string json = pluginBusy ? busyFields("live") : getLiveJSONFields(pv);
	if(textPv.empty())
		return json;

	json += ",\"textPv\":\"" + StringMacros::escapeJSONStringEntities(textPv) + "\"," +
	        (pluginBusy ? busyFields("liveText") : getLiveJSONFields(textPv, "liveText"));
	if(alarmTime <= 0)
		return json;

	std::lock_guard<std::mutex> lock(alarmTextsMutex_);
	if(alarmTexts_.size() > MAX_ALARM_TEXTS)
		alarmTexts_.clear();  // old alarms, rarely
	AlarmText_t& alarmText = alarmTexts_[std::make_pair(textPv, alarmTime)];
	const time_t now       = time(0);
	if(!alarmText.final && !pluginBusy && now - alarmText.checkedAt >= ALARM_TEXT_RETRY_S)
	{
		alarmText.checkedAt = now;
		try
		{
			alarmText.final =
			    KafkaAlarmReader::getAlarmTextFromHistoryJSON(
			        interface_->getAlarmHistoryJSON(
			            "alarmText", textPv + " " + std::to_string(alarmTime), 1),
			        alarmText.text,
			        alarmText.textTime) ||
			    now - alarmTime > ALARM_TEXT_WAIT_S;
		}
		catch(...)
		{
			__SUP_COUT_WARN__ << "The text of the alarm of " << pv << " at " << alarmTime
			                  << " could not be read from the history." << __E__;
		}
	}
	if(alarmText.textTime)
	{
		std::string text = alarmText.text;
		for(auto& c : text)  // control characters are illegal in JSON
			if((unsigned char)c < 0x20 || c == 0x7f)
				c = ' ';
		json += ",\"alarmText\":\"" + StringMacros::escapeJSONStringEntities(text) +
		        "\",\"alarmTextTime\":" + std::to_string(alarmText.textTime);
	}
	return json;
}  // end getAlarmLiveJSONFields()

//==============================================================================
/// getLiveJSONFields
///	Returns JSON fields (no braces) liveValue, liveTime [s since epoch], liveSeverity,
/// 	liveState with the current value of the channel in the controls plugin.
///	liveState is one of: connected, connecting (no value received so far), or the
/// 	reason why there is no value.
///	The field names start with prefix (default "live").
///
///	Note: must be called with the plugin lock.
std::string SlowControlsDashboardSupervisor::getLiveJSONFields(const std::string& channel,
                                                               const std::string& prefix)
{
	// the alarm server pv names may have a protocol prefix
	std::string name = channel;
	if(name.find("://") != std::string::npos)
		name = name.substr(name.find("://") + 3);

	std::string value, severity, state, valueTime = "0";
	try
	{
		// Time, Value, Status, Severity
		const std::array<std::string, 4> current = interface_->getCurrentValue(name);
		if(current[0] == "PV Not Found" || current[1] == "NF")
			state = "not known to the controls plugin";
		else if(current[2] == "DC" || current[0] == "N/a")
			state = "connecting";
		else
		{
			state    = "connected";
			value    = current[1];
			severity = current[3] == "NO_ALARM" ? "" : current[3];
			if(current[0].find_first_not_of("0123456789") == std::string::npos &&
			   current[0].size() && current[0].size() < 12)
				valueTime = current[0];
		}
	}
	catch(...)
	{
		state = "the controls plugin failed to give the value";
	}

	// the value of some PVs (e.g., char records) may have control characters, which are illegal in JSON
	for(auto* field : {&value, &severity})
		for(auto& c : *field)
			if((unsigned char)c < 0x20 || c == 0x7f)
				c = ' ';

	return "\"" + prefix + "Value\":\"" + StringMacros::escapeJSONStringEntities(value) +
	       "\",\"" + prefix + "Time\":" + valueTime + ",\"" + prefix + "Severity\":\"" +
	       StringMacros::escapeJSONStringEntities(severity) + "\",\"" + prefix +
	       "State\":\"" + StringMacros::escapeJSONStringEntities(state) + "\"";
}  // end getLiveJSONFields()

//==============================================================================
void SlowControlsDashboardSupervisor::GetAlarmsLogData(cgicc::Cgicc&    cgiIn,
                                                       HttpXmlDocument& xmlOut)
{
	__SUP_COUT__ << "Requesting alarms log data!" << __E__;

	std::string channelList = CgiDataUtilities::postData(cgiIn, "pvList");

	__SUP_COUT__ << this->getApplicationDescriptor()->getLocalId() << " "
	             << "Getting Alarms Log for " << channelList << __E__;
	__SUP_COUT__ << "channelList.size(): " << channelList.size() << __E__;

	std::vector<std::vector<std::string>> alarmsLog;

	// create lambda function to fill JSONMessage
	std::function<void(HttpXmlDocument&, std::vector<std::vector<std::string>>&)>
	    jsonFiller = [](HttpXmlDocument&                       xmlOut,
	                    std::vector<std::vector<std::string>>& alarmsLog) {
		    if(alarmsLog.size())
			    for(auto& alarmRow : alarmsLog)
			    {
				    std::string JSONMessage = "{ ";
				    JSONMessage += "\"id\":\"" + alarmRow[0] + "\",";
				    JSONMessage += "\"pvName\":\"" + alarmRow[1] + "\",";
				    JSONMessage += "\"pvValue\":\"" + alarmRow[2] + "\",";
				    JSONMessage += "\"pvStatus\":\"" + alarmRow[3] + "\",";
				    JSONMessage += "\"pvSeverity\":\"" + alarmRow[4] + "\",";
				    JSONMessage += "\"pvTime\":\"" + alarmRow[5] + "\",";

				    JSONMessage = JSONMessage.substr(0, JSONMessage.length() - 1);
				    JSONMessage += "}";
				    xmlOut.addTextElementToData("JSON", JSONMessage);  // add to response
				    // __SUP_COUT__ << JSONMessage << __E__;
			    }
	    };

	if(channelList.size() > 0)
	{
		std::string channel;
		size_t      pos = 0;
		size_t      nextPos;
		while((nextPos = channelList.find(",", pos)) != std::string::npos)
		{
			channel = channelList.substr(pos, nextPos - pos);

			alarmsLog = interface_->getAlarmsLog(channel);
			__SUP_COUT__ << "get Alarms Log for channel: " << channel << __E__;
			jsonFiller(xmlOut, alarmsLog);
			pos = nextPos + 1;
		}
	}
	else
	{
		alarmsLog = interface_->getAlarmsLog("");
		__SUP_COUT__ << "get Alarms Log for all channels" << __E__;
		jsonFiller(xmlOut, alarmsLog);
	}
}  // end GetAlarmsLogData()

//==============================================================================
void SlowControlsDashboardSupervisor::GetUserPermissions(
    cgicc::Cgicc& /*cgiIn*/,
    HttpXmlDocument& /*xmlOut*/,
    const WebUsers::RequestUserInfo& /*userInfo*/)
{ return; }

//==============================================================================
void SlowControlsDashboardSupervisor::GenerateUID(cgicc::Cgicc& /*cgiIn*/,
                                                  HttpXmlDocument& xmlOut,
                                                  std::string      channelList)
{
	__SUP_COUT__ << this->getApplicationDescriptor()->getLocalId() << " "
	             << "Generating UID" << __E__;

	std::set<std::string> channelDependencies;
	StringMacros::getSetFromString(channelList, channelDependencies);

	// make entry for new UID_ in UID-to-channel map
	channelDependencyLookupMap_.insert(
	    std::pair<int, std::set<std::string>>(++UID_, channelDependencies));

	uidPollTimeMap_.insert(std::pair<int, long int>(UID_, std::time(NULL)));

	__SUP_COUT__ << this->getApplicationDescriptor()->getLocalId() << " NEW UID: " << UID_
	             << " maps to " << channelDependencies.size() << " channels" << __E__;

	xmlOut.addTextElementToData("JSON",
	                            std::string("{ \"message\": \"") + std::to_string(UID_) +
	                                "\"}");  // add to response
}  // end GenerateUID()

//==============================================================================
/// GetList
///	Returns the list of the channels of the controls plugin, as JSON.
///
///	Parameters:
///		format		:= JSON (default, array of the channel names) or JSONdetails (e.g., for
///						the EPICS plugin, the channels of the archiver with description, units
///						and alarm limits)
void SlowControlsDashboardSupervisor::GetList(cgicc::Cgicc&    cgiIn,
                                              HttpXmlDocument& xmlOut)
{
	if(interface_ != NULL)
	{
		const std::string format =
		    CgiDataUtilities::getOrPostData(cgiIn, "format") == "JSONdetails"
		        ? "JSONdetails"
		        : "JSON";
		__SUP_COUT__ << "Interface is defined! Attempting to get list in format "
		             << format << "!" << __E__;
		std::string list;
		try
		{
			list = interface_->getList(format);
		}
		catch(std::runtime_error& e)
		{
			__SUP_SS__ << "Channel list request failed: " << e.what() << __E__;
			__SUP_SS_THROW__;
		}

		__SUP_COUT__ << "Channel list of " << list.size() << " characters." << __E__;

		xmlOut.addTextElementToData("JSON", list);  // add to response
	}
	else
	{
		__SUP_COUT__ << "Interface undefined! Failed to get list!" << __E__;
		xmlOut.addTextElementToData("JSON", "[\"None\"]");
	}
}  // end GetList()

//==============================================================================
void SlowControlsDashboardSupervisor::GetPages(cgicc::Cgicc& /*cgiIn*/,
                                               HttpXmlDocument& xmlOut)
{
	std::vector<std::string> pages;

	listFiles("", true, &pages);

	std::string returnJSON = "[";
	for(auto it = pages.begin(); it != pages.end(); it++)
	{
		if(*it != "." && *it != "..")
			returnJSON += "\"" + *it + "\", ";
	}
	if(returnJSON.size() > 2 && returnJSON.compare("[") != 0)
	{
		__SUP_COUT__ << "Found pages on server!" << __E__;
		returnJSON.resize(returnJSON.size() - 2);
		returnJSON += "]";
	}
	else
	{
		// No pages on the server
		__SUP_COUT__ << "No pages found on server!" << __E__;
		returnJSON = "[\"None\"]";
	}
	__SUP_COUT__ << returnJSON << __E__;

	xmlOut.addTextElementToData("JSON", returnJSON);  // add to response
}  // end GetPages()

//==============================================================================
void SlowControlsDashboardSupervisor::loadPage(
    cgicc::Cgicc& /*cgiIn*/,
    HttpXmlDocument& xmlOut,
    std::string      page,
    const WebUsers::RequestUserInfo& /*userInfo*/)
{
	page = StringMacros::decodeURIComponent(page);

	// FIXME Filter out malicious attacks i.e. ../../../../../ stuff
	struct stat buffer;
	if(page.find("..") != std::string::npos)
	{
		__SUP_COUT__ << this->getApplicationDescriptor()->getLocalId()
		             << "Error! Request using '..': " << page << __E__;
	}
	else if(page.find("~") != std::string::npos)
	{
		__SUP_COUT__ << this->getApplicationDescriptor()->getLocalId()
		             << "Error! Request using '~': " << page << __E__;
	}
	else if(!(stat(page.c_str(), &buffer) == 0))
	{
		__SUP_COUT__ << this->getApplicationDescriptor()->getLocalId()
		             << "Error! File not found: " << page << __E__;
	}
	// Remove double / in path

	__SUP_COUT__ << page << __E__;

	if(page.at(0) == '/')
	{
		__SUP_COUT__ << "First character is '/'" << __E__;
		page.erase(page.begin(), page.begin() + 1);
		__SUP_COUT__ << page << __E__;
	}

	std::string file = PAGES_DIRECTORY;
	file += page;
	__SUP_COUT__ << this->getApplicationDescriptor()->getLocalId()
	             << "Trying to load page: " << page << __E__;
	__SUP_COUT__ << this->getApplicationDescriptor()->getLocalId()
	             << "Trying to load page: " << file << __E__;
	// read file
	// for each line in file

	std::ifstream infile(file);
	if(infile.fail())
	{
		__SUP_COUT__ << "Failed reading file: " << file << __E__;

		xmlOut.addTextElementToData("Time", "[\"Not Found\"]");   // add to response
		xmlOut.addTextElementToData("Notes", "[\"Not Found\"]");  // add to response
		xmlOut.addTextElementToData(
		    "Page", StringMacros::encodeURIComponent(page));  // add to response
		return;
	}
	__SUP_COUT__ << "Reading file" << __E__;

	std::string time         = "";
	std::string notes        = "";
	std::string controlsPage = "";

	for(std::string line; getline(infile, line);)
	{
		__SUP_COUT__ << line << __E__;
		if(!line.substr(0, 5).compare("Time:"))
		{
			time = line.substr(6);
		}
		else if(!line.substr(0, 6).compare("Notes:"))
		{
			notes = line.substr(7);
		}
		else if(!line.substr(0, 5).compare("Page:"))
		{
			controlsPage = line.substr(6);
		}
	}
	__SUP_COUT__ << "Finished reading file" << __E__;
	__SUP_COUTV__(time);
	__SUP_COUTV__(notes);
	__SUP_COUTV__(controlsPage);

	xmlOut.addTextElementToData("Time", time);          // add to response
	xmlOut.addTextElementToData("Notes", notes);        // add to response
	xmlOut.addTextElementToData("Page", controlsPage);  // add to response
}  // end loadPage()

//==============================================================================
void SlowControlsDashboardSupervisor::loadPhoebusPage(
    cgicc::Cgicc& /*cgiIn*/,
    HttpXmlDocument& xmlOut,
    std::string      page,
    const WebUsers::RequestUserInfo& /*userInfo*/)
{
	page = StringMacros::decodeURIComponent(page);

	// FIXME Filter out malicious attacks i.e. ../../../../../ stuff
	struct stat buffer;
	if(page.find("..") != std::string::npos)
	{
		__SUP_COUT__ << this->getApplicationDescriptor()->getLocalId()
		             << "Error! Request using '..': " << page << __E__;
	}
	else if(page.find("~") != std::string::npos)
	{
		__SUP_COUT__ << this->getApplicationDescriptor()->getLocalId()
		             << "Error! Request using '~': " << page << __E__;
	}
	else if(!(stat(page.c_str(), &buffer) == 0))
	{
		__SUP_COUT__ << this->getApplicationDescriptor()->getLocalId()
		             << "Error! File not found: " << page << __E__;
	}
	// Remove double / in path

	__SUP_COUT__ << page << __E__;

	if(page.at(0) == '/')
	{
		__SUP_COUT__ << "First character is '/'" << __E__;
		page.erase(page.begin(), page.begin() + 1);
		__SUP_COUT__ << page << __E__;
	}

	std::string file = PAGES_DIRECTORY;
	file += page;
	__SUP_COUT__ << this->getApplicationDescriptor()->getLocalId()
	             << "Trying to load page: " << page << __E__;
	__SUP_COUT__ << this->getApplicationDescriptor()->getLocalId()
	             << "Trying to load page: " << file << __E__;

	// read file
	__SUP_COUT__ << "Reading file" << __E__;
	std::ifstream infile(file);
	if(infile.fail())
	{
		__SUP_COUT__ << "Failed reading file: " << file << __E__;
		xmlOut.addTextElementToData(
		    "Page", StringMacros::encodeURIComponent(page));  // add to response
		return;
	}

	std::string xml;
	for(std::string line; getline(infile, line);)
	{
		xml += line + "\n";
	}
	__SUP_COUT__ << xml << __E__;
	xmlOut.addTextElementToData("PHOEBUS", xml);

}  // end loadPhoebusPage()

//==============================================================================
void SlowControlsDashboardSupervisor::SaveControlsPage(
    cgicc::Cgicc& cgiIn,
    HttpXmlDocument& /*xmlOut*/,
    const WebUsers::RequestUserInfo& /*userInfo*/)
{
	__SUP_COUT__ << "ControlsDashboard wants to create a Controls Page!" << __E__;

	std::string controlsPageName = CgiDataUtilities::postData(cgiIn, "Name");
	std::string pageString       = CgiDataUtilities::postData(cgiIn, "Page");
	std::string Time             = CgiDataUtilities::postData(cgiIn, "Time");
	std::string Notes =
	    StringMacros::decodeURIComponent(CgiDataUtilities::postData(cgiIn, "Notes"));
	std::string isControlsPagePublic = CgiDataUtilities::postData(cgiIn, "isPublic");

	__SUP_COUTV__(controlsPageName);
	__SUP_COUTV__(pageString);
	__SUP_COUTV__(Notes);
	__SUP_COUTV__(Time);
	__SUP_COUTV__(isControlsPagePublic);

	if(controlsPageName == "")
		return;

	std::string fullPath;
	if(isControlsPagePublic == "true")
		fullPath = (std::string)PAGES_PUBLIC_DIRECTORY;
	else
		fullPath = (std::string)PAGES_PRIVATE_DIRECTORY;

	__SUP_COUTV__(fullPath);

	std::string file = fullPath + controlsPageName;

	__SUP_COUTV__("Saving Controls Page to: " + file);

	std::string extension = file.substr(file.length() - 4, 4);
	if(extension != ".dat")
	{
		__SUP_COUT__ << "Extension : " << extension << __E__;
		file += std::string(".dat");
	}
	__SUP_COUT__ << this->getApplicationDescriptor()->getLocalId()
	             << "Trying to save page: " << controlsPageName << __E__;
	__SUP_COUT__ << this->getApplicationDescriptor()->getLocalId()
	             << "Trying to save page as: " << file << __E__;
	// read file
	// for each line in file

	std::ofstream outputFile;
	outputFile.open(file);
	if(!outputFile.is_open())
	{
		__SUP_SS__ << "Failed to open file for writing: " << file << __E__;
		__SUP_SS_THROW__;
	}
	outputFile << "Time: " << Time << "\n";
	outputFile << "Notes: " << Notes << "\n";
	outputFile << "Page: " << pageString;
	outputFile.close();

	__SUP_COUT__ << "Finished writing file" << __E__;

	return;
}

//==============================================================================
void SlowControlsDashboardSupervisor::SavePhoebusControlsPage(
    cgicc::Cgicc& cgiIn,
    HttpXmlDocument& /*xmlOut*/,
    const WebUsers::RequestUserInfo& /*userInfo*/)
{
	__SUP_COUT__ << "ControlsDashboard wants to create a Controls Page!" << __E__;

	std::string controlsPageName     = CgiDataUtilities::postData(cgiIn, "Name");
	std::string pageString           = CgiDataUtilities::postData(cgiIn, "Page");
	std::string isControlsPagePublic = CgiDataUtilities::postData(cgiIn, "isPublic");

	__SUP_COUTV__(controlsPageName);
	__SUP_COUTV__(pageString);
	__SUP_COUTV__(isControlsPagePublic);

	if(controlsPageName == "")
		return;

	std::string fullPath;
	if(isControlsPagePublic == "true")
		fullPath = (std::string)PAGES_PUBLIC_DIRECTORY;
	else
		fullPath = (std::string)PAGES_PRIVATE_DIRECTORY;

	__SUP_COUTV__(fullPath);

	std::string file = fullPath + controlsPageName;

	__SUP_COUTV__("Saving Controls Page to: " + file);

	std::string extension = file.substr(file.length() - 4, 4);
	if(extension != ".bob")
	{
		__SUP_COUT__ << "Extension : " << extension << __E__;
		file += std::string(".bob");
	}
	__SUP_COUT__ << this->getApplicationDescriptor()->getLocalId()
	             << "Trying to save page: " << controlsPageName << __E__;
	__SUP_COUT__ << this->getApplicationDescriptor()->getLocalId()
	             << "Trying to save page as: " << file << __E__;
	// read file
	// for each line in file

	std::ofstream outputFile;
	outputFile.open(file);
	if(!outputFile.is_open())
	{
		__SUP_SS__ << "Failed to open file for writing: " << file << __E__;
		__SUP_SS_THROW__;
	}
	outputFile << pageString << "\n";
	outputFile.close();

	__SUP_COUT__ << "Finished writing file" << __E__;

	return;
}

//==============================================================================
void SlowControlsDashboardSupervisor::saveImageFile(
    cgicc::Cgicc& cgiIn,
    HttpXmlDocument& /*xmlOut*/,
    const WebUsers::RequestUserInfo& /*userInfo*/)
{
	__SUP_COUT__ << "ControlsDashboard wants to save the image file uploaded!" << __E__;

	std::string                         isImagePublic = cgiIn("isPublic");
	const std::vector<cgicc::FormFile>& files         = cgiIn.getFiles();
	std::string                         filename;
	std::ofstream                       myfile;
	std::string                         fullPath;

	__SUP_COUTV__(files.size());
	__SUP_COUTV__(isImagePublic);

	if(isImagePublic == "true")
		fullPath = (std::string)PAGES_PUBLIC_DIRECTORY;
	else
		fullPath = (std::string)PAGES_PRIVATE_DIRECTORY;

	for(unsigned int i = 0; i < files.size(); ++i)
	{
		filename = files[i].getFilename();
		filename = fullPath + filename;
		__COUT__ << "file " << i << " - " << filename << std::endl;

		myfile.open(filename.c_str());
		if(myfile.is_open())
		{
			files[i].writeToStream(myfile);
			myfile.close();
			__SUP_COUT__ << "Finished writing image file" << __E__;
		}
	}

	return;
}

//==============================================================================
void SlowControlsDashboardSupervisor::Subscribe(cgicc::Cgicc& /*cgiIn*/,
                                                HttpXmlDocument& /*xmlOut*/)
{
}

//==============================================================================
void SlowControlsDashboardSupervisor::Unsubscribe(cgicc::Cgicc& /*cgiIn*/,
                                                  HttpXmlDocument& /*xmlOut*/)
{
}

//==============================================================================
//==============================================================================
//================================================== UTILITIES
//===========================================================
//==============================================================================
bool SlowControlsDashboardSupervisor::isDir(std::string dir)
{
	struct stat fileInfo;
	stat(dir.c_str(), &fileInfo);
	if(S_ISDIR(fileInfo.st_mode))
	{
		return true;
	}
	else
	{
		return false;
	}
}

//==============================================================================
void SlowControlsDashboardSupervisor::listFiles(std::string               innerDir,
                                                bool                      recursive,
                                                std::vector<std::string>* pages)
{
	std::string baseDir = PAGES_DIRECTORY;
	baseDir += innerDir;
	DIR*           dp;
	struct dirent* dirp;
	if((dp = opendir(baseDir.c_str())) == NULL)
	{
		__SUP_COUT__ << "[ERROR: " << errno << " ] Couldn't open " << baseDir << "."
		             << __E__;
		return;
	}
	else
	{
		while((dirp = readdir(dp)) != NULL)
		{
			if(dirp->d_name != std::string(".") && dirp->d_name != std::string(".."))
			{
				if(isDir(baseDir + dirp->d_name) == true && recursive == true)
				{
					// pages->push_back(baseDir + dirp->d_name);
					__SUP_COUT__ << "[DIR]\t" << baseDir << dirp->d_name << "/" << __E__;
					listFiles(std::string("") + dirp->d_name + "/", true, pages);
				}
				else
				{
					pages->push_back(innerDir + dirp->d_name);
					__SUP_COUT__ << "[FILE]\t" << baseDir << innerDir << dirp->d_name
					             << __E__;
				}
			}
		}
		closedir(dp);
	}
}
