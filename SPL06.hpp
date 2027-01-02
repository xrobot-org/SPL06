#pragma once

// clang-format off
/* === MODULE MANIFEST V2 ===
module_description: Goertek SPL06 气压传感器驱动模块 / Driver Module for the Goertek SPL06 barometric pressure sensor
depends: []
=== END MANIFEST === */
// clang-format on

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <variant>

#include "gpio.hpp"
#include "i2c.hpp"
#include "libxr_def.hpp"
#include "logger.hpp"
#include "message.hpp"
#include "ramfs.hpp"
#include "spi.hpp"
#include "thread.hpp"
#include "timebase.hpp"

/**
 * @brief SPL06 气压传感器驱动，支持 SPI 和 I2C，采样并发布温度、气压和估算高度。
 *        Driver for the SPL06 barometric pressure sensor supporting SPI and I2C;
 *        samples the sensor and publishes the temperature, pressure and estimated height.
 */
class SPL06
{
 public:
  /**
   * @brief 补偿后的测量结果，由数据 Topic 发布。
   *        Compensated measurement published on the data Topic.
   */
  struct Data
  {
    float temperature_c = 0.0f;  ///< 温度，℃ Temperature, °C
    float pressure_pa = 0.0f;    ///< 气压，Pa Pressure, Pa
    float height_cm = 0.0f;      ///< 估算高度，cm Estimated height, cm
  };

  /**
   * @brief 从芯片读出的校准系数。
   *        Calibration coefficients read from the chip.
   */
  struct Calibration
  {
    int16_t c0 = 0;   ///< 温度系数 c0 Temperature coefficient c0
    int16_t c1 = 0;   ///< 温度系数 c1 Temperature coefficient c1
    int32_t c00 = 0;  ///< 气压系数 c00 Pressure coefficient c00
    int32_t c10 = 0;  ///< 气压系数 c10 Pressure coefficient c10
    int16_t c01 = 0;  ///< 气压系数 c01 Pressure coefficient c01
    int16_t c11 = 0;  ///< 气压系数 c11 Pressure coefficient c11
    int16_t c20 = 0;  ///< 气压系数 c20 Pressure coefficient c20
    int16_t c21 = 0;  ///< 气压系数 c21 Pressure coefficient c21
    int16_t c30 = 0;  ///< 气压系数 c30 Pressure coefficient c30
  };

  /**
   * @brief 构造 SPL06：配置 SPI，检查产品 ID，读取校准系数，启动连续测量并创建采样线程。
   *        Construct SPL06: configure the SPI, check the product ID, read the calibration
   *        coefficients, start continuous measurement and create the sampling thread.
   *
   * @param spi SPL06 所在的 SPI 总线。
   *            SPI bus connected to the SPL06.
   * @param cs SPL06 的片选 GPIO（低电平有效）。
   *           Chip-select GPIO for the SPL06 (active low).
   * @param ramfs 接收 `spl06` 命令的 RamFS。
   *              RamFS that receives the `spl06` command.
   * @param data_topic_name 数据 Topic 名称。
   *                        Name of the data Topic.
   * @param sample_period_ms 两次采样之间的休眠时间，单位 ms。
   *                         Sleep between two samples, in ms.
   * @param task_stack_depth 采样线程栈深。
   *                         Stack depth of the sampling thread.
   */
  SPL06(LibXR::SPI& spi, LibXR::GPIO& cs, LibXR::RamFS& ramfs,
        const char* data_topic_name = "spl06_data",
        uint32_t sample_period_ms = 50, size_t task_stack_depth = 1024)
      : sample_period_ms_(sample_period_ms),
        topic_(LibXR::Topic::CreateTopic<Data>(data_topic_name)),
        bus_(std::in_place_type<SpiOps>, spi, cs),
        cmd_file_(LibXR::RamFS::CreateFile("spl06", CommandFunc, this))
  {
    ramfs.Add(cmd_file_);

    cs.Write(true);
    {
      auto& ops = std::get<SpiOps>(bus_);
      [[maybe_unused]] auto guard = ops.lock();
      ASSERT(guard.Error() == LibXR::ErrorCode::OK);
      [[maybe_unused]] const auto ans =
          spi.SetConfig({.clock_polarity = LibXR::SPI::ClockPolarity::HIGH,
                         .clock_phase = LibXR::SPI::ClockPhase::EDGE_2,
                         .prescaler = LibXR::SPI::Prescaler::DIV_4});
      ASSERT(ans == LibXR::ErrorCode::OK);
    }

    InitSensor(task_stack_depth);
  }

  /**
   * @brief 构造 SPL06（I2C）：检查产品 ID，读取校准系数，启动连续测量并创建采样线程。
   *        Construct SPL06 over I2C: check the product ID, read the calibration
   *        coefficients, start continuous measurement and create the sampling thread.
   *
   * @param i2c 连接 SPL06 的 I2C 总线。
   *            I2C bus connected to the SPL06.
   * @param ramfs 接收 `spl06` 命令的 RamFS。
   *              RamFS that receives the `spl06` command.
   * @param dev_addr 7 位 I2C 从机地址（0x76 或 0x77）。
   *                 7-bit I2C slave address (0x76 or 0x77).
   * @param data_topic_name 数据 Topic 名称。
   *                        Name of the data Topic.
   * @param sample_period_ms 两次采样之间的休眠时间，单位 ms。
   *                         Sleep between two samples, in ms.
   * @param task_stack_depth 采样线程栈深。
   *                         Stack depth of the sampling thread.
   */
  SPL06(LibXR::I2C& i2c, LibXR::RamFS& ramfs, uint8_t dev_addr = 0x77,
        const char* data_topic_name = "spl06_data",
        uint32_t sample_period_ms = 50, size_t task_stack_depth = 1024)
      : dev_addr_(dev_addr),
        sample_period_ms_(sample_period_ms),
        topic_(LibXR::Topic::CreateTopic<Data>(data_topic_name)),
        bus_(std::in_place_type<I2cOps>, i2c, dev_addr),
        cmd_file_(LibXR::RamFS::CreateFile("spl06", CommandFunc, this))
  {
    ramfs.Add(cmd_file_);
    InitSensor(task_stack_depth);
  }

  /**
   * @brief 监控回调：任一输出为 NaN 时输出告警。
   *        Monitor callback: log a warning when any output is NaN.
   */
  void OnMonitor()
  {
    if (std::isnan(data_.pressure_pa) || std::isnan(data_.temperature_c) ||
        std::isnan(data_.height_cm))
    {
      XR_LOG_WARN("SPL06: NaN data detected.");
    }
  }

 private:
  static constexpr uint8_t REG_PSR_B2 = 0x00;
  static constexpr uint8_t REG_TMP_B2 = 0x03;
  static constexpr uint8_t REG_PRS_CFG = 0x06;
  static constexpr uint8_t REG_TMP_CFG = 0x07;
  static constexpr uint8_t REG_MEAS_CFG = 0x08;
  static constexpr uint8_t REG_CFG_REG = 0x09;
  static constexpr uint8_t REG_RESET = 0x0C;
  static constexpr uint8_t REG_PRODUCT_ID = 0x0D;

  void InitSensor(size_t task_stack_depth)
  {
    for (uint8_t attempt = 0; attempt < 5; ++attempt)
    {
      chip_id_ = ReadReg(REG_PRODUCT_ID);
      if (chip_id_ == 0x10)
      {
        break;
      }
      LibXR::Thread::Sleep(10);
    }
    ASSERT(chip_id_ == 0x10);

    if (std::holds_alternative<I2cOps>(bus_))
    {
      WriteReg(REG_RESET, 0x09);
      LibXR::Thread::Sleep(50);
    }

    for (uint8_t attempt = 0; attempt < 10; ++attempt)
    {
      if ((ReadReg(REG_MEAS_CFG) & 0x80u) != 0u)
      {
        break;
      }
      LibXR::Thread::Sleep(5);
    }

    ReadCalibration();
    RateSet(0, 128, 16);
    RateSet(1, 8, 8);
    StartContinuous(3);

    XR_LOG_PASS("SPL06: Init succeeded.");

    thread_.Create(this, ThreadFunc, "spl06_thread", task_stack_depth,
                   LibXR::Thread::Priority::HIGH);
  }

  static constexpr uint32_t kSpiTimeoutMs = 20U;
  static constexpr uint32_t kI2cTimeoutMs = 50U;

  void WriteReg(uint8_t reg, uint8_t value)
  {
    if (auto* spi = std::get_if<SpiOps>(&bus_))
    {
      const uint8_t tx[2] = {static_cast<uint8_t>(reg & 0x7Fu), value};
      [[maybe_unused]] const auto ec =
          spi->rw(LibXR::RawData{}, LibXR::ConstRawData(tx, sizeof(tx)));
    }
    else
    {
      auto& i2c = std::get<I2cOps>(bus_);
      [[maybe_unused]] const auto ec = i2c.mem_write(
          reg, LibXR::ConstRawData(&value, 1), LibXR::I2C::MemAddrLength::BYTE_8);
    }
  }

  uint8_t ReadReg(uint8_t reg, bool* ok = nullptr)
  {
    if (auto* spi = std::get_if<SpiOps>(&bus_))
    {
      const uint8_t tx[2] = {static_cast<uint8_t>(reg | 0x80u), 0x00u};
      uint8_t rx[2] = {};
      const auto ec =
          spi->rw(LibXR::RawData(rx, sizeof(rx)), LibXR::ConstRawData(tx, sizeof(tx)));
      if (ok != nullptr)
      {
        *ok = (ec == LibXR::ErrorCode::OK);
      }
      return ec == LibXR::ErrorCode::OK ? rx[1] : 0u;
    }
    uint8_t value = 0;
    auto& i2c = std::get<I2cOps>(bus_);
    const auto ec =
        i2c.mem_read(reg, LibXR::RawData(&value, 1U), LibXR::I2C::MemAddrLength::BYTE_8);
    if (ok != nullptr)
    {
      *ok = (ec == LibXR::ErrorCode::OK);
    }
    return ec == LibXR::ErrorCode::OK ? value : 0u;
  }

  static int32_t SignExtend12(uint32_t value)
  {
    value &= 0xFFFu;
    return (value & 0x800u) ? static_cast<int32_t>(value | 0xFFFFF000u)
                            : static_cast<int32_t>(value);
  }

  static int32_t SignExtend20(uint32_t value)
  {
    value &= 0xFFFFFu;
    return (value & 0x80000u) ? static_cast<int32_t>(value | 0xFFF00000u)
                              : static_cast<int32_t>(value);
  }

  static int32_t SignExtend24(uint32_t value)
  {
    value &= 0xFFFFFFu;
    return (value & 0x800000u) ? static_cast<int32_t>(value | 0xFF000000u)
                               : static_cast<int32_t>(value);
  }

  void ReadCalibration()
  {
    calibration_.c0 =
        SignExtend12((static_cast<uint32_t>(ReadReg(0x10)) << 4) | (ReadReg(0x11) >> 4));
    calibration_.c1 = SignExtend12(((static_cast<uint32_t>(ReadReg(0x11)) & 0x0F) << 8) |
                                   ReadReg(0x12));
    const uint8_t reg15 = ReadReg(0x15);
    calibration_.c00 =
        SignExtend20((static_cast<uint32_t>(ReadReg(0x13)) << 12) |
                     (static_cast<uint32_t>(ReadReg(0x14)) << 4) | (reg15 >> 4));
    calibration_.c10 =
        SignExtend20(((static_cast<uint32_t>(reg15) & 0x0Fu) << 16) |
                     (static_cast<uint32_t>(ReadReg(0x16)) << 8) | ReadReg(0x17));
    calibration_.c01 =
        static_cast<int16_t>((static_cast<uint32_t>(ReadReg(0x18)) << 8) | ReadReg(0x19));
    calibration_.c11 =
        static_cast<int16_t>((static_cast<uint32_t>(ReadReg(0x1A)) << 8) | ReadReg(0x1B));
    calibration_.c20 =
        static_cast<int16_t>((static_cast<uint32_t>(ReadReg(0x1C)) << 8) | ReadReg(0x1D));
    calibration_.c21 =
        static_cast<int16_t>((static_cast<uint32_t>(ReadReg(0x1E)) << 8) | ReadReg(0x1F));
    calibration_.c30 =
        static_cast<int16_t>((static_cast<uint32_t>(ReadReg(0x20)) << 8) | ReadReg(0x21));
  }

  void RateSet(uint8_t sensor, uint8_t sample_rate, uint8_t over_sample)
  {
    uint8_t reg = 0;
    int32_t k = 524288;

    switch (sample_rate)
    {
      case 2:
        reg |= (1u << 4);
        break;
      case 4:
        reg |= (2u << 4);
        break;
      case 8:
        reg |= (3u << 4);
        break;
      case 16:
        reg |= (4u << 4);
        break;
      case 32:
        reg |= (5u << 4);
        break;
      case 64:
        reg |= (6u << 4);
        break;
      case 128:
        reg |= (7u << 4);
        break;
      default:
        break;
    }

    switch (over_sample)
    {
      case 2:
        reg |= 1u;
        k = 1572864;
        break;
      case 4:
        reg |= 2u;
        k = 3670016;
        break;
      case 8:
        reg |= 3u;
        k = 7864320;
        break;
      case 16:
        reg |= 4u;
        k = 253952;
        break;
      case 32:
        reg |= 5u;
        k = 516096;
        break;
      case 64:
        reg |= 6u;
        k = 1040384;
        break;
      case 128:
        reg |= 7u;
        k = 2088960;
        break;
      default:
        break;
    }

    if (sensor == 0)
    {
      kp_ = static_cast<float>(k);
      WriteReg(REG_PRS_CFG, reg);
      if (over_sample > 8)
      {
        WriteReg(REG_CFG_REG, ReadReg(REG_CFG_REG) | 0x04);
      }
    }
    else
    {
      kt_ = static_cast<float>(k);
      WriteReg(REG_TMP_CFG, reg | 0x80);
      if (over_sample > 8)
      {
        WriteReg(REG_CFG_REG, ReadReg(REG_CFG_REG) | 0x08);
      }
    }
  }

  void StartContinuous(uint8_t mode) { WriteReg(REG_MEAS_CFG, mode + 4); }

  int32_t ReadRawPressure(bool* ok = nullptr)
  {
    uint8_t raw[3] = {0};
    bool b0 = false;
    bool b1 = false;
    bool b2 = false;
    // Each byte is read with its own SPI register transaction.
    raw[0] = ReadReg(REG_PSR_B2 + 0, &b0);
    raw[1] = ReadReg(REG_PSR_B2 + 1, &b1);
    raw[2] = ReadReg(REG_PSR_B2 + 2, &b2);
    if (ok != nullptr)
    {
      *ok = b0 && b1 && b2;
    }
    return SignExtend24((static_cast<uint32_t>(raw[0]) << 16) |
                        (static_cast<uint32_t>(raw[1]) << 8) | raw[2]);
  }

  int32_t ReadRawTemperature(bool* ok = nullptr)
  {
    uint8_t raw[3] = {0};
    bool b0 = false;
    bool b1 = false;
    bool b2 = false;
    raw[0] = ReadReg(REG_TMP_B2 + 0, &b0);
    raw[1] = ReadReg(REG_TMP_B2 + 1, &b1);
    raw[2] = ReadReg(REG_TMP_B2 + 2, &b2);
    if (ok != nullptr)
    {
      *ok = b0 && b1 && b2;
    }
    return SignExtend24((static_cast<uint32_t>(raw[0]) << 16) |
                        (static_cast<uint32_t>(raw[1]) << 8) | raw[2]);
  }

  float CalculateTemperature(int32_t raw_temperature) const
  {
    float t_sc = static_cast<float>(raw_temperature) / kt_;
    return static_cast<float>(calibration_.c0) * 0.5f +
           static_cast<float>(calibration_.c1) * t_sc;
  }

  float CalculatePressure(int32_t raw_pressure, int32_t raw_temperature) const
  {
    float t_sc = static_cast<float>(raw_temperature) / kt_;
    float p_sc = static_cast<float>(raw_pressure) / kp_;
    float qua2 = static_cast<float>(calibration_.c10) +
                 p_sc * (static_cast<float>(calibration_.c20) +
                         p_sc * static_cast<float>(calibration_.c30));
    float qua3 = t_sc * p_sc *
                 (static_cast<float>(calibration_.c11) +
                  p_sc * static_cast<float>(calibration_.c21));
    return static_cast<float>(calibration_.c00) + p_sc * qua2 +
           t_sc * static_cast<float>(calibration_.c01) + qua3;
  }

  bool Update()
  {
    bool temp_ok = false;
    bool pres_ok = false;
    const int32_t raw_temperature = ReadRawTemperature(&temp_ok);
    const int32_t raw_pressure = ReadRawPressure(&pres_ok);
    if (!temp_ok || !pres_ok)
    {
      return false;
    }
    data_.temperature_c = CalculateTemperature(raw_temperature);
    data_.pressure_pa = CalculatePressure(raw_pressure, raw_temperature);
    float alt_3 = (101400.0f - data_.pressure_pa) / 1000.0f;
    data_.height_cm =
        0.82f * alt_3 * alt_3 * alt_3 + 9.0f * (101400.0f - data_.pressure_pa);
    return true;
  }

  static void ThreadFunc(SPL06* spl06)
  {
    bool read_failed = false;
    while (true)
    {
      if (spl06->Update())
      {
        read_failed = false;
        spl06->topic_.Publish(spl06->data_);
      }
      else if (!read_failed)
      {
        read_failed = true;
        XR_LOG_WARN("SPL06: bus read failed.");
      }
      LibXR::Thread::Sleep(spl06->sample_period_ms_);
    }
  }

  static int CommandFunc(SPL06* spl06, int argc, char** argv)
  {
    if (argc == 1)
    {
      LibXR::STDIO::Printf<"Usage:\r\n">();
      LibXR::STDIO::Printf<
          "  show [time_ms] [interval_ms] - Print pressure, temperature and "
          "height.\r\n">();
      return 0;
    }

    if (argc == 4 && std::strcmp(argv[1], "show") == 0)
    {
      int time_ms = std::atoi(argv[2]);
      int interval_ms = std::atoi(argv[3]);
      interval_ms = std::clamp(interval_ms, 10, 1000);

      while (time_ms > 0)
      {
        LibXR::STDIO::Printf<"SPL06: pressure=%fPa temp=%fC height=%fcm\r\n">(
            spl06->data_.pressure_pa, spl06->data_.temperature_c, spl06->data_.height_cm);
        LibXR::Thread::Sleep(interval_ms);
        time_ms -= interval_ms;
      }
      return 0;
    }

    LibXR::STDIO::Printf<"Error: Invalid arguments.\r\n">();
    return -1;
  }

  uint8_t dev_addr_ = 0x77;
  uint32_t sample_period_ms_ = 50;
  uint8_t chip_id_ = 0;
  float kp_ = 524288.0f;
  float kt_ = 524288.0f;
  Calibration calibration_;
  Data data_;
  LibXR::Topic topic_;
  struct SpiOps
  {
    LibXR::SPIDevice dev;
    LibXR::Sync<&LibXR::BusDevice::Lock> lock;
    LibXR::SyncTimed<&LibXR::SPIDevice::ReadAndWrite> rw;
    SpiOps(LibXR::SPI& spi, LibXR::GPIO& cs)
        : dev(spi.RegisterDevice(&cs, false)),
          lock(LibXR::MakeSync(dev.Lock)),
          rw(LibXR::MakeSync(dev.ReadAndWrite,
                             std::chrono::milliseconds{kSpiTimeoutMs}))
    {
    }
  };
  struct I2cOps
  {
    LibXR::I2CDevice dev;
    LibXR::SyncTimed<&LibXR::I2CDevice::MemRead> mem_read;
    LibXR::SyncTimed<&LibXR::I2CDevice::MemWrite> mem_write;
    I2cOps(LibXR::I2C& i2c, uint8_t dev_addr)
        : dev(i2c.RegisterDevice(dev_addr)),
          mem_read(
              LibXR::MakeSync(dev.MemRead, std::chrono::milliseconds{kI2cTimeoutMs})),
          mem_write(
              LibXR::MakeSync(dev.MemWrite, std::chrono::milliseconds{kI2cTimeoutMs}))
    {
    }
  };
  std::variant<SpiOps, I2cOps> bus_;
  LibXR::RamFS::File cmd_file_;
  LibXR::Thread thread_;
};
