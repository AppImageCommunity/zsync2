// gtest includes
#include <gtest/gtest.h>

// system includes
#include <cerrno>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

// local includes
#include "zsclient.h"
#include "zsmake.h"

using namespace std;
using namespace zsync2;

namespace {
    ZSyncClient* client = nullptr;
    // what was synced, in turn, and the progress reported at that time
    vector<ino_t> synced;
    vector<double> progressWhenSynced;
    // the call that fails, counted from 1
    size_t failingSync = 0;
}

// stands in for the one of the C library, also in libzsync2
extern "C" int fsync(int fd) {
    struct stat s{};
    fstat(fd, &s);
    synced.push_back(s.st_ino);
    progressWhenSynced.push_back(client->progress());

    if (synced.size() == failingSync) {
        errno = EIO;
        return -1;
    }
    return 0;
}

namespace {
    string contentsOf(const string& path) {
        ifstream ifs(path, ios::binary);
        ostringstream oss;
        oss << ifs.rdbuf();
        return oss.str();
    }

    void write(const string& path, const string& contents) {
        ofstream ofs(path, ios::binary);
        ofs << contents;
    }

    ino_t inodeOf(const string& path) {
        struct stat s{};
        return stat(path.c_str(), &s) == 0 ? s.st_ino : 0;
    }

    // the seed file has all data of the new file, so that no server is needed
    class Sync : public ::testing::Test {
    protected:
        string dir;
        string newContents;

        void SetUp() override {
            char path[] = "/tmp/zsync2-test-XXXXXX";
            ASSERT_NE(mkdtemp(path), nullptr);
            dir = path;
            ASSERT_EQ(mkdir((dir + "/cwd").c_str(), 0700), 0);

            // a multiple of the block size, other lengths are wrong in the .zsync file (#85)
            for (int i = 0; i < 50 * 2048; i++)
                newContents += static_cast<char>((i * 7919) >> 5);

            write(dir + "/new", newContents);
            write(dir + "/seed", "something else in front" + newContents);
            write(dir + "/cwd/new", "old");

            ZSyncFileMaker maker(dir + "/new");
            maker.setUrl("http://127.0.0.1:9/new");
            maker.setBlockSize(2048);
            ASSERT_TRUE(maker.calculateBlockSums());
            ASSERT_TRUE(maker.saveZSyncFile(dir + "/new.zsync"));

            synced.clear();
            progressWhenSynced.clear();
            failingSync = 0;

            client = new ZSyncClient(dir + "/new.zsync");
            ASSERT_TRUE(client->setCwd(dir + "/cwd"));
            client->addSeedFile(dir + "/seed");
        }

        void TearDown() override {
            delete client;
            client = nullptr;
            for (const auto* name : {"/new", "/seed", "/new.zsync", "/cwd/new", "/cwd/new.part", "/cwd/new.zs-old"})
                unlink((dir + name).c_str());
            rmdir((dir + "/cwd").c_str());
            rmdir(dir.c_str());
        }
    };

    TEST_F(Sync, TestFinishedOnlyWhenSynced) {
        EXPECT_EQ(client->progress(), 0);
        EXPECT_TRUE(client->run());
        EXPECT_EQ(client->progress(), 1);

        const auto file = inodeOf(dir + "/cwd/new");
        EXPECT_TRUE(contentsOf(dir + "/cwd/new") == newContents);
        // the contents before the new name, then the name
        EXPECT_EQ(synced, (vector<ino_t>{file, file, inodeOf(dir + "/cwd")}));
        for (const auto progress : progressWhenSynced)
            EXPECT_LT(progress, 1);
    }

    TEST_F(Sync, TestOldFileStaysWhenContentsCannotBeSynced) {
        failingSync = 1;
        EXPECT_FALSE(client->run());
        EXPECT_LT(client->progress(), 1);
        EXPECT_EQ(contentsOf(dir + "/cwd/new"), "old");
    }

    TEST_F(Sync, TestFailsWhenNameCannotBeSynced) {
        failingSync = 3;
        EXPECT_FALSE(client->run());
        EXPECT_LT(client->progress(), 1);
        EXPECT_EQ(contentsOf(dir + "/cwd/new.zs-old"), "old");
    }
}

int main(int argc, char **argv) {
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
