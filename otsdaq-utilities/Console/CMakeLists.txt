cet_make_exec(NAME otsConsoleFwd SOURCE MF_ReceiveAndForward.cpp)


#For Console Supervisor
cet_make_library(LIBRARY_NAME Console
SOURCE ConsoleSupervisor.cc OtsKafkaReader.cc version.cc
		 LIBRARIES PUBLIC
		 otsdaq::CoreSupervisors
		 otsdaq::NetworkUtilities
)

# Optional reading of the ots Kafka topics, for the Kafka Viewer page (enabled if librdkafka and nlohmann json are found)
#	Note: same as for the Kafka alarm reading of the SlowControlsDashboard, the header location can be given by environment variable RDKAFKA_ROOT
find_path(RDKAFKA_INCLUDE_DIR librdkafka/rdkafka.h
		 HINTS ENV RDKAFKA_ROOT PATH_SUFFIXES include)
find_library(RDKAFKA_LIBRARY NAMES rdkafka librdkafka.so.1
		 HINTS ENV RDKAFKA_ROOT PATH_SUFFIXES lib lib64)
find_path(NLOHMANN_JSON_INCLUDE_DIR nlohmann/json.hpp)
if(RDKAFKA_INCLUDE_DIR AND RDKAFKA_LIBRARY AND NLOHMANN_JSON_INCLUDE_DIR)
	message(STATUS "Console: Kafka Viewer reading enabled with ${RDKAFKA_LIBRARY}")
	target_include_directories(Console SYSTEM PRIVATE ${RDKAFKA_INCLUDE_DIR} ${NLOHMANN_JSON_INCLUDE_DIR})
	target_link_libraries(Console PRIVATE ${RDKAFKA_LIBRARY})
	target_compile_definitions(Console PRIVATE OTS_HAVE_RDKAFKA)
else()
	message(STATUS "Console: Kafka Viewer reading disabled, librdkafka or nlohmann json not found")
endif()

install_headers()
install_source()
