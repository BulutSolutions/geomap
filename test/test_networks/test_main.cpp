#include <initializer_list>
#include <unity.h>
#include "network_store.h"

void setUp() {}
void tearDown() {}
using networks::List;
static void ordering_and_removal() {
    List list{};
    list.version = 1;
    for (const char* name : {"One", "Two", "Three", "Four", "Five"}) {
        TEST_ASSERT_TRUE(networks::edit(list, name, "", false));
    }
    TEST_ASSERT_FALSE(networks::edit(list, "Six", "", false));
    TEST_ASSERT_EQUAL_STRING("Five", list.entries[0].ssid);
    TEST_ASSERT_TRUE(networks::edit(list, "Two", "test-only", false));
    TEST_ASSERT_EQUAL(5, list.count);
    TEST_ASSERT_EQUAL_STRING("Two", list.entries[0].ssid);
    TEST_ASSERT_EQUAL_STRING("test-only", list.entries[0].password);
    TEST_ASSERT_TRUE(networks::edit(list, "Two", "", true));
    TEST_ASSERT_EQUAL_STRING("Five", list.entries[0].ssid);
    TEST_ASSERT_EQUAL_STRING("One", list.entries[3].ssid);
    TEST_ASSERT_EQUAL(4, list.count);
    TEST_ASSERT_FALSE(networks::edit(list, "Two", "", true));
    TEST_ASSERT_TRUE(networks::edit(list, "Six", "", false));
}
static void bounds_and_corruption() {
    List list{};
    TEST_ASSERT_FALSE(networks::valid(list));
    list.version = 1;
    TEST_ASSERT_TRUE(networks::valid(list));
    TEST_ASSERT_FALSE(networks::valid_entry("", ""));
    TEST_ASSERT_FALSE(networks::valid_entry("Example", "short"));
    char field[66];
    memset(field, 'a', sizeof(field));
    TEST_ASSERT_FALSE(networks::valid_entry("Example", field));
    field[64] = 0;
    TEST_ASSERT_TRUE(networks::valid_entry("Example", field));
    field[0] = 'z';
    TEST_ASSERT_FALSE(networks::valid_entry("Example", field));
    field[33] = 0;
    TEST_ASSERT_FALSE(networks::valid_entry(field, ""));
    field[32] = 0;
    TEST_ASSERT_TRUE(networks::valid_entry(field, ""));
    list.count = 6;
    TEST_ASSERT_FALSE(networks::valid(list));
    list.count = 1;
    memset(list.entries[0].ssid,'a',sizeof(list.entries[0].ssid));
    TEST_ASSERT_FALSE(networks::valid(list));
}
int main() {
    UNITY_BEGIN();
    RUN_TEST(ordering_and_removal);
    RUN_TEST(bounds_and_corruption);
    return UNITY_END();
}
