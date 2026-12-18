# core-user-fbs: TestAccessControlList constructs meta::OpenReq / CloseReq, whose
# ReqBase pulls in flat::UserInfo's out-of-line constructor (fbs/core/user/User.cc).
target_add_test(test_common common fdb jinja2cpp mgmtd-fbs core-user-fbs)
