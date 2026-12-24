#include <map>
#include <memory>
  std::map<std::string, std::unique_ptr<std::string>> session_values;
  /** Every GREATEST() and LEAST() of the statement compares only texts */
  bool has_text_extremes= false;
