// gtest includes
#include <gtest/gtest.h>

// system includes
#include <cstdlib>
#include <dirent.h>
#include <fcntl.h>
#include <fstream>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

// local includes
#include "zsclient.h"
#include "zsmake.h"

using namespace std;
using namespace zsync2;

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

    size_t entriesIn(const string& path) {
        size_t count = 0;
        DIR* dir = opendir(path.c_str());
        while (dir != nullptr && readdir(dir) != nullptr)
            count++;
        if (dir != nullptr)
            closedir(dir);
        return count;
    }

    // the seed file has all data of the new file, so that no server is needed
    class TargetFile : public ::testing::Test {
    protected:
        string dir;
        string newContents;
        int fd = -1;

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

            ZSyncFileMaker maker(dir + "/new");
            maker.setUrl("http://127.0.0.1:9/new");
            maker.setBlockSize(2048);
            ASSERT_TRUE(maker.calculateBlockSums());
            ASSERT_TRUE(maker.saveZSyncFile(dir + "/new.zsync"));

            fd = open((dir + "/target").c_str(), O_RDWR | O_CREAT | O_EXCL, 0600);
            ASSERT_GE(fd, 0);
        }

        void TearDown() override {
            if (fd >= 0)
                close(fd);
            for (const auto* name : {"/new", "/seed", "/new.zsync", "/target", "/cwd/new"})
                unlink((dir + name).c_str());
            rmdir((dir + "/cwd").c_str());
            rmdir(dir.c_str());
        }
    };

    TEST_F(TargetFile, TestIsFilled) {
        // would be a seed file and then be replaced without a target file
        write(dir + "/cwd/new", "stays");
        const auto entries = entriesIn(dir + "/cwd");

        ZSyncClient client(dir + "/new.zsync");
        ASSERT_TRUE(client.setCwd(dir + "/cwd"));
        client.addSeedFile(dir + "/seed");
        ASSERT_TRUE(client.setTargetFile(fd));
        EXPECT_TRUE(client.run());

        EXPECT_TRUE(contentsOf(dir + "/target") == newContents);
        EXPECT_EQ(contentsOf(dir + "/cwd/new"), "stays");
        EXPECT_EQ(entriesIn(dir + "/cwd"), entries);

        // still the caller's
        EXPECT_NE(fcntl(fd, F_GETFD), -1);
        // too late
        EXPECT_FALSE(client.setTargetFile(fd));
    }

    TEST_F(TargetFile, TestRecompressionIsRefused) {
        auto control = contentsOf(dir + "/new.zsync");
        control.insert(control.find("\n\n") + 1, "Recompress: 1f8b0800000000000003 --best\n");
        write(dir + "/new.zsync", control);

        ZSyncClient client(dir + "/new.zsync");
        ASSERT_TRUE(client.setCwd(dir + "/cwd"));
        client.addSeedFile(dir + "/seed");
        ASSERT_TRUE(client.setTargetFile(fd));
        EXPECT_FALSE(client.run());
        EXPECT_EQ(contentsOf(dir + "/target"), "");
    }

    TEST_F(TargetFile, TestIsNotNeeded) {
        ZSyncClient client(dir + "/new.zsync");
        ASSERT_TRUE(client.setCwd(dir + "/cwd"));
        client.addSeedFile(dir + "/seed");
        EXPECT_TRUE(client.run());

        EXPECT_TRUE(contentsOf(dir + "/cwd/new") == newContents);
        EXPECT_EQ(contentsOf(dir + "/target"), "");
    }
}

int main(int argc, char **argv) {
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
