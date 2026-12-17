// SPDX-License-Identifier: Apache-2.0
// CloudFront viewer request function for docs.dev.infuse-iot.com.
function handler(event) {
    var request = event.request;
    if (request.uri !== '/') {
        return request;
    }

    return {
        statusCode: 301,
        statusDescription: 'Moved Permanently',
        headers: {
            location: { value: '/latest/index.html' }
        }
    };
}
