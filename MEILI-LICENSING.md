# MeiLi licensing and additional permission

The MeiLi copyright holders offer their original code and documentation in this repository under the [Elastic License 2.0](LICENSE), with the additional permission below. Third-party material is governed by its own license and notices.

## Additional permission for free hosting

For the MeiLi material they license, the copyright holders grant you additional permission to provide the software, including modified versions, to third parties as a hosted or managed service giving users access to a substantial set of its features or functionality, provided that access to that service is entirely free of charge. Neither you nor anyone acting on your behalf may require payment or other consideration for that access, whether separately or as part of a paid subscription, product or service. This permission applies solely to the hosted-service limitation. All other terms of the Elastic License 2.0 continue to apply. Pass along this notice with any copy for which you rely on this additional permission.

## Commercial hosting

Before offering that kind of hosted or managed service for a fee, obtain a separate written commercial license from the applicable MeiLi rights holders. This covers paid access offered through an API as well as through a user interface. To request terms, contact the maintainers through the [MeiLi repository](https://github.com/jiachangkun02/MeiLi).

A company may run MeiLi internally under the public license. For example, a call center may use it to run its own appointment-booking agent. Charging for an application that uses MeiLi internally does not by itself trigger the hosting limitation. What matters is whether customers get hosted access to a substantial set of MeiLi's own features.

## Third-party notices

| Component | License |
|---|---|
| Rigtorp SPSCQueue | [MIT](third_party/rigtorp-spscqueue/LICENSE) |
| Boost.Pool header subset | [Boost Software License 1.0](third_party/boost-pool/LICENSE_1_0.txt) |
| GoogleTest | [BSD 3-Clause](third_party/googletest/LICENSE) |
| libdatachannel and libjuice [ICE patch](third_party/libdatachannel/ice-restart.patch), [transport concurrency patch](third_party/libdatachannel/transport-concurrency.patch), [standard header fix](third_party/libdatachannel/configuration-algorithm.patch) and [SCTP concurrency patch](third_party/libdatachannel/sctp-parallel.patch) | [Mozilla Public License 2.0](third_party/libdatachannel/LICENSE) |
| usrsctp [atomic reads patch](third_party/libdatachannel/usrsctp-atomics.patch) | [BSD 2-Clause and BSD 3-Clause](third_party/libdatachannel/usrsctp-NOTICES) |
| libSRTP [Windows logging patch](third_party/libdatachannel/srtp-windows-format.patch) | [BSD 3-Clause](third_party/libdatachannel/libsrtp-LICENSE) |
| Folly (including XLOG) | `LICENSE` in [Folly 5b47ae4](third_party/folly/folly-5b47ae4.tar.gz) |
| fast_float | `LICENSE-APACHE`, `LICENSE-BOOST` and `LICENSE-MIT` in [fast_float 8.0.0](third_party/folly/fast_float-8.0.0.tar.gz) |
| fmt | `LICENSE` in [fmt 12.1.0](third_party/folly/fmt-12.1.0.tar.gz) |
| glog | `COPYING` in [glog 3411d58](third_party/folly/glog-3411d58.tar.gz) |
| libevent | `LICENSE` in [libevent 4d9b432](third_party/folly/libevent-4d9b432.tar.gz) |

Node packages installed from the lockfiles retain their own licenses and notices.
