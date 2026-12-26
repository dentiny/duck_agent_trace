#include "secret_resolver.hpp"

#include "duckdb/catalog/catalog_transaction.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types/value.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/secret/secret.hpp"
#include "duckdb/main/secret/secret_manager.hpp"

namespace duckdb {

namespace {

bool TryGetSecretString(const KeyValueSecret &secret, const char *key, string &out) {
	Value val;
	if (!secret.TryGetValue(Identifier(key), val) || val.IsNull()) {
		return false;
	}
	out = val.ToString();
	return !out.empty();
}

bool TryGetSecretBool(const KeyValueSecret &secret, const char *key, bool &out) {
	Value val;
	if (!secret.TryGetValue(Identifier(key), val) || val.IsNull()) {
		return false;
	}
	out = BooleanValue::Get(val.DefaultCastAs(LogicalType::BOOLEAN));
	return true;
}

void AppendS3Options(const KeyValueSecret &secret, vector<LanceStorageOption> &opts) {
	string val;
	if (TryGetSecretString(secret, "key_id", val)) {
		opts.push_back(LanceStorageOption {"aws_access_key_id", val});
	}
	if (TryGetSecretString(secret, "secret", val)) {
		opts.push_back(LanceStorageOption {"aws_secret_access_key", val});
	}
	if (TryGetSecretString(secret, "session_token", val)) {
		opts.push_back(LanceStorageOption {"aws_session_token", val});
	}
	if (TryGetSecretString(secret, "region", val)) {
		opts.push_back(LanceStorageOption {"aws_region", val});
	}

	bool use_ssl = true;
	if (TryGetSecretBool(secret, "use_ssl", use_ssl) && !use_ssl) {
		opts.push_back(LanceStorageOption {"allow_http", "true"});
	}
	if (TryGetSecretString(secret, "endpoint", val)) {
		if (!StringUtil::Contains(val, "://")) {
			val = (use_ssl ? "https://" : "http://") + val;
		}
		opts.push_back(LanceStorageOption {"aws_endpoint", val});
	}
	if (TryGetSecretString(secret, "url_style", val) && StringUtil::Lower(val) == "path") {
		opts.push_back(LanceStorageOption {"aws_virtual_hosted_style_request", "false"});
	}
}

void AppendGcsOptions(const KeyValueSecret &secret, vector<LanceStorageOption> &opts) {
	string val;
	if (TryGetSecretString(secret, "service_account_key", val)) {
		opts.push_back(LanceStorageOption {"google_service_account_key", val});
	}
	if (TryGetSecretString(secret, "key_id", val)) {
		opts.push_back(LanceStorageOption {"aws_access_key_id", val});
	}
	if (TryGetSecretString(secret, "secret", val)) {
		opts.push_back(LanceStorageOption {"aws_secret_access_key", val});
	}
}

void AppendAzureOptions(const KeyValueSecret &secret, vector<LanceStorageOption> &opts) {
	string val;
	if (TryGetSecretString(secret, "account_name", val)) {
		opts.push_back(LanceStorageOption {"azure_storage_account_name", val});
	}
	if (TryGetSecretString(secret, "account_key", val)) {
		opts.push_back(LanceStorageOption {"azure_storage_account_key", val});
	}
	if (TryGetSecretString(secret, "sas_token", val)) {
		opts.push_back(LanceStorageOption {"azure_storage_sas_token", val});
	}
	if (TryGetSecretString(secret, "endpoint", val)) {
		opts.push_back(LanceStorageOption {"azure_storage_endpoint", val});
	}
}

SecretMatch LookupFirstMatch(SecretManager &manager, CatalogTransaction &tx, const string &uri,
                             const vector<const char *> &types) {
	for (const char *type : types) {
		auto match = manager.LookupSecret(tx, uri, type);
		if (match.HasMatch()) {
			return match;
		}
	}
	return SecretMatch();
}

} // namespace

vector<LanceStorageOption> ResolveLanceStorageOptions(ClientContext &context, const string &uri) {
	vector<LanceStorageOption> opts;
	const auto lowered = StringUtil::Lower(uri);

	enum class CloudProvider { LOCAL, S3, R2, GCS, AZURE };
	CloudProvider provider = CloudProvider::LOCAL;
	if (StringUtil::StartsWith(lowered, "s3://") || StringUtil::StartsWith(lowered, "s3a://") ||
	    StringUtil::StartsWith(lowered, "s3n://")) {
		provider = CloudProvider::S3;
	} else if (StringUtil::StartsWith(lowered, "r2://")) {
		provider = CloudProvider::R2;
	} else if (StringUtil::StartsWith(lowered, "gs://") || StringUtil::StartsWith(lowered, "gcs://")) {
		provider = CloudProvider::GCS;
	} else if (StringUtil::StartsWith(lowered, "az://") || StringUtil::StartsWith(lowered, "abfs://") ||
	           StringUtil::StartsWith(lowered, "abfss://")) {
		provider = CloudProvider::AZURE;
	} else {
		return opts;
	}

	auto &manager = SecretManager::Get(context);
	auto tx = CatalogTransaction::GetSystemCatalogTransaction(context);

	SecretMatch match;
	switch (provider) {
	case CloudProvider::S3:
		match = LookupFirstMatch(manager, tx, uri, {"s3", "r2"});
		break;
	case CloudProvider::R2:
		match = LookupFirstMatch(manager, tx, uri, {"r2", "s3"});
		break;
	case CloudProvider::GCS:
		match = LookupFirstMatch(manager, tx, uri, {"gcs"});
		break;
	case CloudProvider::AZURE:
		match = LookupFirstMatch(manager, tx, uri, {"azure"});
		break;
	case CloudProvider::LOCAL:
		return opts;
	}

	if (!match.HasMatch() || !match.secret_entry || !match.secret_entry->secret) {
		return opts;
	}
	const auto *kv = dynamic_cast<const KeyValueSecret *>(match.secret_entry->secret.get());
	if (!kv) {
		return opts;
	}

	switch (provider) {
	case CloudProvider::S3:
	case CloudProvider::R2:
		AppendS3Options(*kv, opts);
		break;
	case CloudProvider::GCS:
		AppendGcsOptions(*kv, opts);
		break;
	case CloudProvider::AZURE:
		AppendAzureOptions(*kv, opts);
		break;
	case CloudProvider::LOCAL:
		break;
	}
	return opts;
}

} // namespace duckdb
