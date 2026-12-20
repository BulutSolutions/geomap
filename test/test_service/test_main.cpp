#include <unity.h>
#include <initializer_list>
#include "service_config.h"

void setUp() {}
void tearDown() {}

static void address_rules() {
    TEST_ASSERT_TRUE(service::valid_address("https://cloud.example/"));
    TEST_ASSERT_TRUE(service::valid_address("https://one-2.a.example/"));
    for (const char* invalid : {"", "https://", "http://host.example/", "https://.example/",
                               "https://a..example/", "https://x-.example/", "https://host.example/?id=1",
                               "https://host.example/data/", "https://hello@host.example/",
                               "https://test.example/\r\nx: 1/", "https://test.example:444/"}) {
        TEST_ASSERT_FALSE(service::valid_address(invalid));
    }
}
static void local_profile() {
    char seed[4+service::capacity]={};
    char url[service::capacity]={};
    TEST_ASSERT_FALSE(service::read_seed(nullptr,0,url));
    TEST_ASSERT_FALSE(service::read_seed(seed,sizeof(seed),url));
    strcpy(seed,"GM01https://cloud.example/");
    TEST_ASSERT_FALSE(service::read_seed(seed,17,url));
    TEST_ASSERT_TRUE(service::read_seed(seed,sizeof(seed),url));
    TEST_ASSERT_EQUAL_STRING("https://cloud.example/",url);
    memset(seed+4,'a',service::capacity);
    memcpy(seed+4,"https://",8);
    TEST_ASSERT_FALSE(service::read_seed(seed,sizeof(seed),url));
    TEST_ASSERT_EQUAL_STRING("https://cloud.example/",url);
}
static void stored_profile() {
    service::Config cfg{};
    TEST_ASSERT_FALSE(service::valid(cfg));
    cfg.networks.version=1;
    TEST_ASSERT_TRUE(service::valid(cfg));
    TEST_ASSERT_TRUE(networks::edit(cfg.networks,"Example","",false));
    strcpy(cfg.address,"https://demo.example/");
    TEST_ASSERT_TRUE(service::valid(cfg));
    memset(cfg.address,'x',sizeof(cfg.address));
    TEST_ASSERT_FALSE(service::valid(cfg));
}
int main() {
    UNITY_BEGIN();
    RUN_TEST(address_rules);
    RUN_TEST(local_profile);
    RUN_TEST(stored_profile);
    return UNITY_END();
}
