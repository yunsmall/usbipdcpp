#include "usbipdcpp/device/IsoPacer.h"

#include "usbipdcpp/device/TransferScheduler.h"

namespace usbipdcpp::device {

SoftwareIsoPacer::SoftwareIsoPacer(TransferScheduler &scheduler) : scheduler_(scheduler) {
}

void SoftwareIsoPacer::start() {
    scheduler_.start();
}

void SoftwareIsoPacer::stop() {
    scheduler_.stop();
}

void SoftwareIsoPacer::submit(TransferResponder &responder, const UsbEndpoint &ep, EndpointAttributes type,
                              std::chrono::microseconds data_duration, std::uint32_t seqnum,
                              TransferHandle transfer, Processor processor) {
    scheduler_.submit(responder, ep, type, data_duration, seqnum, std::move(transfer), std::move(processor));
}

void SoftwareIsoPacer::on_urb_done(std::uint8_t ep_address, std::uint32_t seqnum) {
    scheduler_.on_urb_done(ep_address, seqnum);
}

bool SoftwareIsoPacer::cancel(std::uint32_t seqnum) {
    return scheduler_.cancel(seqnum);
}

} // namespace usbipdcpp::device
