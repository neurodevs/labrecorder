#include <chrono>
#include <cstddef>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <iterator>
#include <lsl_cpp.h>
#include <string>
#include <thread>

class recording;

extern "C" {
recording *recording_create(const char *filename, const char **watchfor,
	std::size_t watchfor_count, const char **info_keys, const char **info_values,
	std::size_t info_count);
void recording_stop(recording *instance);
void recording_delete(recording *instance);
}

static int failures = 0;

static void check(bool condition, const std::string &message) {
	if (!condition) {
		std::cerr << "FAIL: " << message << "\n";
		++failures;
	}
}

static std::string contents_of(const std::string &filename) {
	std::ifstream file(filename, std::ios::binary);
	return std::string(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
}

static lsl::stream_outlet marker_outlet(const std::string &type) {
	return lsl::stream_outlet(
		lsl::stream_info(type, type, 1, lsl::IRREGULAR_RATE, lsl::cf_string, type + "-source"));
}

static recording *start_recording(const std::string &filename, const std::string &type) {
	const std::string query = "type='" + type + "'";
	const char *watchfor[] = {query.c_str()};
	return recording_create(filename.c_str(), watchfor, 1, nullptr, nullptr, 0);
}

static std::string finish_recording(recording *instance, const std::string &filename) {
	recording_stop(instance);
	recording_delete(instance);

	const std::string contents = contents_of(filename);
	std::remove(filename.c_str());
	return contents;
}

static void push_marker(lsl::stream_outlet &outlet, const std::string &marker) {
	outlet.push_sample(&marker);
}

static void wait_ms(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

static int count_of(const std::string &text, const std::string &contents) {
	int count = 0;
	for (auto at = contents.find(text); at != std::string::npos;
		 at = contents.find(text, at + text.size()))
		++count;
	return count;
}

static void records_every_sample_pushed_between_create_and_stop() {
	const std::string filename = "test_recording_all.xdf";
	auto outlet = marker_outlet("TestAllSamples");
	auto *instance = start_recording(filename, "TestAllSamples");

	const int num_markers = 200;
	for (int i = 0; i < num_markers; ++i) {
		push_marker(outlet, "[marker-" + std::to_string(i) + "]");
		wait_ms(5);
	}

	const std::string contents = finish_recording(instance, filename);

	check(count_of("[marker-0]", contents) == 1, "Did not record the first sample!");
	check(count_of("[marker-199]", contents) == 1, "Did not record the last sample!");

	const int recorded = count_of("[marker-", contents);
	check(recorded == num_markers, "Should have recorded " + std::to_string(num_markers) +
									   " samples, not " + std::to_string(recorded) + "!");
}

static void records_a_lone_sample_pushed_just_before_stop() {
	const std::string filename = "test_recording_lone.xdf";
	auto outlet = marker_outlet("TestLoneSample");
	auto *instance = start_recording(filename, "TestLoneSample");

	wait_ms(1000);
	push_marker(outlet, "[lone-marker]");

	const std::string contents = finish_recording(instance, filename);
	check(count_of("[lone-marker]", contents) == 1, "Did not record a lone sample before stop!");
}

static void records_a_stream_that_appears_later_once() {
	const std::string filename = "test_recording_late.xdf";
	auto *instance = start_recording(filename, "TestLateStream");

	auto outlet = marker_outlet("TestLateStream");
	outlet.wait_for_consumers(12);
	push_marker(outlet, "[late-marker]");
	wait_ms(200);

	const std::string contents = finish_recording(instance, filename);
	check(count_of("[late-marker]", contents) == 1, "Did not record a stream that appeared later!");
	check(count_of("<name>TestLateStream</name>", contents) == 1,
		"Did not record the late stream exactly once!");
}

static void counts_every_sample_in_the_footer() {
	const std::string filename = "test_recording_count.xdf";
	auto outlet = marker_outlet("TestSampleCount");
	auto *instance = start_recording(filename, "TestSampleCount");

	for (int i = 0; i < 5; ++i) {
		push_marker(outlet, "[counted-marker]");
		wait_ms(50);
	}

	const std::string contents = finish_recording(instance, filename);
	check(count_of("[counted-marker]", contents) == 5, "Did not record all 5 samples!");
	check(count_of("<sample_count>5</sample_count>", contents) == 1,
		"Did not count every sample in the footer!");
}

int main() {
	records_every_sample_pushed_between_create_and_stop();
	records_a_lone_sample_pushed_just_before_stop();
	records_a_stream_that_appears_later_once();
	counts_every_sample_in_the_footer();

	if (failures == 0) std::cout << "All recording tests passed.\n";
	return failures == 0 ? 0 : 1;
}
